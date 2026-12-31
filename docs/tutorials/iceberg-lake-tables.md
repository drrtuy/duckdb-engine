# MariaDB DuckDB Tutorial: Iceberg Lake Tables

## Overview

An *Iceberg lake table* is an `ENGINE=DuckDB` table whose rows live in an
[Apache Iceberg](https://iceberg.apache.org/) table of a REST catalog, not in the DuckDB database
file. You map it with three table options:

```sql
CREATE TABLE events (...) ENGINE=DuckDB
  LAKE_CATALOG='lake' LAKE_SCHEMA='demo' LAKE_TABLE='events';
```

* Reads are pushed down to DuckDB's Iceberg scan, so aggregations, joins with InnoDB tables and
  everything else the engine pushes down work as on any DuckDB table.
* Lake tables are read-only. MariaDB never changes the data or the schema of the Iceberg table:
  `INSERT`, `REPLACE`, `LOAD DATA`, `UPDATE`, `DELETE`, `TRUNCATE` and `ALTER TABLE` are refused, and
  the catalog is attached read-only inside DuckDB. Other Iceberg clients write the table; MariaDB
  sees their commits on the next query.
* Endpoint and credentials never reach the table definition (`.frm`, `SHOW CREATE TABLE`). An
  administrator registers a *catalog* once, with a DuckDB secret that holds the credentials.
* `DROP TABLE` drops the mapping only; the Iceberg table and its data stay.

This tutorial runs everything on one machine against Apache's Iceberg REST test server.

## Build the plugin with Iceberg support

Iceberg support is off by default because it pulls in two more DuckDB extensions (`avro`, `iceberg`)
and their native libraries (roaring, jansson, snappy, zlib, lzma, bzip2, zstd). Their sources are
fetched when DuckDB is configured, so the first build needs network access.

```sh
# Native dependencies, here with vcpkg in classic mode (distribution packages work too)
vcpkg install --triplet=x64-linux roaring jansson snappy zlib liblzma bzip2 zstd

cmake -S . -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DWITH_DUCKDB_LAKE=ON \
  -DDUCKDB_LAKE_DEPS_PREFIX=$VCPKG_ROOT/installed/x64-linux
cmake --build build -j 8
```

`DUCKDB_LAKE_DEPS_PREFIX` is the install prefix holding `lib/libroaring.a` and the others; leave it
out to use the system's libraries. The C code of `avro` is built with `-std=gnu17`, which newer GCC
versions need.

## Start an Iceberg REST catalog

```sh
mkdir -p /tmp/iceberg-warehouse
docker run -d --name iceberg-rest -p 8181:8181 --user $(id -u):$(id -g) \
  -v /tmp/iceberg-warehouse:/tmp/iceberg-warehouse \
  -e CATALOG_WAREHOUSE=/tmp/iceberg-warehouse \
  apache/iceberg-rest-fixture
```

`mariadbd` only reads the table's metadata and data files, so the server's OS user needs read access
to the warehouse (a local directory here, an object-store path in production) and no write access.
`--user` makes the catalog write its files as you, so that the client that creates the table below can
add data files next to them.

## Configure MariaDB

```ini
[mysqld]
plugin-load-add=ha_duckdb.so
plugin-load-add=DUCKDB_LAKE_SECRET_CREATE=ha_duckdb.so
plugin-load-add=DUCKDB_LAKE_SECRET_CREATE_TOKEN=ha_duckdb.so
plugin-load-add=DUCKDB_LAKE_SECRET_DROP=ha_duckdb.so
plugin-load-add=DUCKDB_LAKE_ATTACH=ha_duckdb.so
plugin-load-add=DUCKDB_LAKE_DETACH=ha_duckdb.so
duckdb-lake-enabled=ON
duckdb-remote-url-prefixes=http://127.0.0.1:8181/
```

(`duckdb.cnf`, installed by the package, already lists the function plugins.)

| Variable | Meaning |
| --- | --- |
| `duckdb_lake_enabled` | Startup-only, default OFF. Enables the functions and `LAKE_*` options. Starting with ON on a build without `WITH_DUCKDB_LAKE` fails at plugin initialisation. |
| `duckdb_lake_secret_directory` | Startup-only. Directory (mode `0700`, created if missing) for the persistent DuckDB secrets. Default `.duckdb_lake_secrets` in the data directory. |
| `duckdb_remote_url_prefixes` | The existing allow-list for remote URLs. A catalog URI and an OAuth2 token endpoint must start with one of the entries; each entry must end in `/`. |

## Register the catalog and its credentials

All functions need the `SUPER` privilege and return `OK`.

```sql
-- OAuth2 client credentials (use duckdb_lake_secret_create_token(name, token) for a bearer token)
SELECT duckdb_lake_secret_create('lake_secret', 'admin', 'password',
                                 'http://127.0.0.1:8181/v1/oauth/tokens');

-- catalog name, warehouse, REST endpoint, secret ('' = no authorization)
SELECT duckdb_lake_attach('lake', 'warehouse', 'http://127.0.0.1:8181', 'lake_secret');
```

The catalog is recorded in the DuckDB database and attached again every time the server starts; the
secret is stored in `duckdb_lake_secret_directory`. A catalog that is down at startup is logged and
skipped, and the server still starts. Once it is reachable again, run the same
`duckdb_lake_attach()` call to attach it without a restart.

`duckdb_remote_url_prefixes` is asked again at every start. A catalog whose endpoint, or whose
secret's OAuth2 token endpoint, is no longer in the list is not contacted: the server logs
`lake catalog '...' is not attached` and starts without it, and reads of its tables fail. The
registration stays, so listing the prefix again and restarting brings the catalog back. Removing a
prefix while the server runs does not detach a catalog that is already attached; restart, or call
`duckdb_lake_detach()`.

A table needs a catalog: there is no `LAKE_*` option that maps a table by the path of its metadata
file, although DuckDB can read one that way (`iceberg_scan('<table path>')`). A storage path has no
REST endpoint for the allow-list above, and takes its credentials from an object-store secret
instead of the catalog's.

## Create an Iceberg table with another client

Mapping needs an existing Iceberg table, and MariaDB does not create or fill one. Use any Iceberg
client that can write: Spark, Trino, Flink, or [PyIceberg](https://py.iceberg.apache.org/) as here.

```sh
python3 -m venv venv && venv/bin/pip install 'pyiceberg[pyarrow]'
venv/bin/python create_events.py
```

```python
# create_events.py
import datetime
import pyarrow as pa
from pyiceberg.catalog import load_catalog

catalog = load_catalog("lake", type="rest", uri="http://127.0.0.1:8181", warehouse="warehouse")
catalog.create_namespace("demo")
schema = pa.schema([
    ("id", pa.int32()),
    ("name", pa.string()),
    ("amount", pa.float64()),
    ("created", pa.timestamp("us")),
])
events = catalog.create_table("demo.events", schema=schema)
events.append(pa.table({
    "id": [1, 2, 3],
    "name": ["signup", "purchase", "purchase"],
    "amount": [0.0, 49.5, 120.25],
    "created": [datetime.datetime(2026, 12, 1, 10, 0, 0),
                datetime.datetime(2026, 12, 2, 11, 30, 0),
                datetime.datetime(2026, 12, 3, 9, 15, 0)],
}, schema=schema))
```

## Map the table

Map it. The MariaDB columns must match the Iceberg ones in number, order, name and DuckDB type;
`CREATE TABLE` fails with the first difference otherwise. The mapping needs `SUPER` like the catalog
functions, and no indexes.

```sql
CREATE DATABASE demo;
USE demo;
CREATE TABLE events (id INT, name VARCHAR(50), amount DOUBLE, created DATETIME)
  ENGINE=DuckDB DEFAULT CHARSET=utf8mb4
  LAKE_CATALOG='lake' LAKE_SCHEMA='demo' LAKE_TABLE='events';

SHOW CREATE TABLE events\G
```

```text
Create Table: CREATE TABLE `events` (
  `id` int(11) DEFAULT NULL,
  `name` varchar(50) DEFAULT NULL,
  `amount` double DEFAULT NULL,
  `created` datetime DEFAULT NULL
) ENGINE=DUCKDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_general_ci `LAKE_CATALOG`='lake' `LAKE_SCHEMA`='demo' `LAKE_TABLE`='events'
```

No endpoint, user or password appears in it.

## Query

```sql
SELECT * FROM events ORDER BY id;
```

```text
+------+----------+--------+---------------------+
| id   | name     | amount | created             |
+------+----------+--------+---------------------+
|    1 | signup   |      0 | 2026-12-01 10:00:00 |
|    2 | purchase |   49.5 | 2026-12-02 11:30:00 |
|    3 | purchase | 120.25 | 2026-12-03 09:15:00 |
+------+----------+--------+---------------------+
```

```sql
SELECT name, count(*) AS c, sum(amount) AS total FROM events GROUP BY name ORDER BY name;
```

```text
+----------+---+--------+
| name     | c | total  |
+----------+---+--------+
| purchase | 2 | 169.75 |
| signup   | 1 |      0 |
+----------+---+--------+
```

Each query reads the table's current snapshot, so rows another client commits show up without any
action in MariaDB.

Lake tables join with InnoDB tables like any other DuckDB table:

```sql
CREATE TABLE kinds (name VARCHAR(50) PRIMARY KEY, label VARCHAR(20)) ENGINE=InnoDB;
INSERT INTO kinds VALUES ('purchase','money'), ('signup','growth');
SELECT k.label, count(*) FROM events e JOIN kinds k ON e.name = k.name GROUP BY k.label;
```

## See how it executes

`EXPLAIN` of the pushed-down query in DuckDB shows the Iceberg scan, with the filter and the
projection pushed into it:

```sql
SELECT run_in_duckdb('EXPLAIN SELECT name, sum(amount) FROM demo.events
                      WHERE amount > 0 GROUP BY name');
```

```text
╭─ Projection ──────────────────╮
│ Projections: name,            │
│              sum(amount)      │
╰───────────────┬───────────────╯
╭─ Hash Group By ───────────────╮
│ Groups: #0                    │
│ Aggregates: __collated_group, │
│             sum(#2)           │
╰───────────────┬───────────────╯
╭─ Projection ──┴───────────────╮
│ Projections: name, name,      │
│              amount           │
╰───────────────┬───────────────╯
╭─ Iceberg Scan ┴───────────────╮
│ Function: ICEBERG_SCAN        │
│ Projections: name, amount     │
│ Filters: amount > 0.0         │
╰───────────────────────────────╯
```

## Writes are refused

Nothing MariaDB runs changes the Iceberg table. A statement that would write is refused when it
locks the table, before any row is read or buffered, so it fails the same way with no rows to write:

```sql
INSERT INTO events VALUES (4,'refund',-10,'2026-12-04 08:00:00');
-- ERROR 1036 (HY000): Table 'events' is read only
INSERT INTO events SELECT * FROM staging;   -- also REPLACE and LOAD DATA
-- ERROR 1036 (HY000): Table 'events' is read only
UPDATE events SET name = 'x' WHERE id = 1;
-- ERROR 1036 (HY000): Table 'events' is read only
DELETE FROM events WHERE id = 1;
-- ERROR 1036 (HY000): Table 'events' is read only
TRUNCATE TABLE events;
-- ERROR 1036 (HY000): Table 'events' is read only
ALTER TABLE events ADD COLUMN z INT;
-- ERROR 1296 (HY000): Got error 168 'ALTER TABLE is not supported on Iceberg lake tables; drop and
-- re-create the mapping instead' from DuckDB
```

The catalog itself is attached with DuckDB's `READ_ONLY` option, so the administrative
`run_in_duckdb()` cannot write through it either:

```sql
SELECT run_in_duckdb('INSERT INTO __lake_lake.demo.events VALUES (4, ''refund'', -10, NULL)');
```

```text
Invalid Input Error: Cannot execute statement of type "INSERT" on database "__lake_lake" which is attached in read-only mode!
```

The table still has the one snapshot PyIceberg committed:

```sql
SELECT run_in_duckdb('SELECT snapshot_id, sequence_number
                      FROM iceberg_snapshots(''__lake_lake.demo.events'')');
```

`RENAME TABLE` (or `ALTER TABLE ... RENAME TO`) works inside one database and renames the mapping.
Like the rename of any other DuckDB table it is committed at once, also with `autocommit=0`, and is
not undone by `ROLLBACK`.
`DROP TABLE` removes the mapping; the Iceberg table and its data stay, and the same `CREATE TABLE`
maps them again. When the Iceberg schema changes, drop the mapping and create it again with the new
columns. `duckdb_lake_detach('lake')` is refused while
a mapping still uses the catalog, and `duckdb_lake_secret_drop()` while a catalog uses the secret.

## Security notes

* Every `duckdb_lake_*` function, and `CREATE TABLE ... LAKE_*`, needs `SUPER`. Anyone with the
  `SELECT` privilege on a mapped table can read the Iceberg table. No MariaDB privilege allows a
  write. MariaDB grants are the only access control on the lake side: the catalog credential belongs
  to the server, not to the user.
* Catalog and token URLs must match `duckdb_remote_url_prefixes`, like remote file reads, when they
  are registered and again at every server start. Redirects followed by the HTTP client are not
  covered, so list only hosts you trust.
* Secrets live in `duckdb_lake_secret_directory`, readable by the server's OS user only. Do not put
  that directory under a backup that is less protected than the data directory.
* The function arguments, including client secrets and tokens, are part of the SQL statement, so
  they appear wherever the server records statements: the general query log, the slow query log, an
  audit plugin (see [`security-model.md`](../security-model.md)). Run them from a session with the
  general log off, or rotate the credential afterwards. The engine's own `duckdb_log_options` query
  logging does not write them.
* The `iceberg` and `avro` extensions are linked statically; the server never downloads extensions.
* `run_in_duckdb()` can read everything the catalog's credential can. Keep it disabled on shared
  servers.
* The read-only attachment is a second barrier, not the access control of the lake: give the
  server a catalog credential that can only read where the catalog supports it.

## Limits of this first version

* Read-only; no schema evolution and no time travel.
* A statement the SELECT pushdown declines (a MariaDB view over the table, `CREATE TABLE ... SELECT`,
  `mariadb-dump`) reads the whole table through the handler and filters in MariaDB.
* `mariadb-dump` writes the mapping and the rows as `INSERT` statements, which a lake table refuses
  on restore. Dump lake tables with `--no-data`, or leave them out with `--ignore-table`.
* The column types of the mapping must be exactly the Iceberg types, compared as DuckDB spells them
  (`DATETIME` is `TIMESTAMP`); string collations are ignored. A column is otherwise checked like
  that of any DuckDB table: string columns must be `utf8mb4`, `utf8mb3` or `ascii`, and there are no
  invisible, generated or `AUTO_INCREMENT` columns.
* `KILL QUERY` and `max_statement_time` stop a read through the handler as they stop a pushed-down
  `SELECT`. A request to the catalog or the object store that is already on the wire is not cut
  short; the statement ends when it returns.
* The REST catalog's own authorization is not mirrored in MariaDB; see the security notes.
* Verified here against Apache's `iceberg-rest-fixture` with a local warehouse directory and OAuth2
  credentials. Object stores (S3) need DuckDB's `httpfs` extension in the build and a matching
  secret, and were not tested.
