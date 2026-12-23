The `ha_duckdb` plugin embeds [DuckDB](https://github.com/duckdb/duckdb) as a MariaDB storage engine. Tables created with `ENGINE=DuckDB` store data in DuckDB's columnar format, and analytical queries against them run through DuckDB's vectorized engine — no ETL, no separate cluster, one SQL interface.

InnoDB and DuckDB tables coexist in the same database, and a single `SELECT` can join across engines. The one shared library also registers helper functions for loading and exporting Parquet/CSV/JSON, checkpointing and inspecting the DuckDB database.

For background, see the project [README](https://github.com/drrtuy/duckdb-engine) and [docs/architecture.md](https://github.com/drrtuy/duckdb-engine/blob/foundry/docs/architecture.md).

# INSTALL

```sql
MariaDB > INSTALL SONAME 'ha_duckdb';
```

This loads the storage engine and all bundled functions. Confirmation:

```sql
MariaDB > SELECT plugin_name, plugin_type, plugin_library, plugin_description
FROM information_schema.PLUGINS WHERE plugin_library LIKE 'ha_duckdb.so';
+------------------------+----------------+----------------+----------------------------------------------------------+
| plugin_name            | plugin_type    | plugin_library | plugin_description                                       |
+------------------------+----------------+----------------+----------------------------------------------------------+
| DUCKDB                 | STORAGE ENGINE | ha_duckdb.so   | DuckDB storage engine                                   |
| RUN_IN_DUCKDB          | FUNCTION       | ha_duckdb.so   | Execute a SQL query in DuckDB and return it as a string |
| DUCKDB_LOAD_PARQUET    | FUNCTION       | ha_duckdb.so   | Load a parquet file (local or remote) into a DuckDB tbl |
| DUCKDB_LOAD_CSV        | FUNCTION       | ha_duckdb.so   | Load a CSV file into a DuckDB table                     |
| DUCKDB_LOAD_JSON       | FUNCTION       | ha_duckdb.so   | Load a JSON file into a DuckDB table                    |
| DUCKDB_EXPORT_PARQUET  | FUNCTION       | ha_duckdb.so   | Write a DuckDB table to a local parquet file           |
| DUCKDB_EXPORT_CSV      | FUNCTION       | ha_duckdb.so   | Write a DuckDB table to a local CSV file               |
| DUCKDB_EXPORT_JSON     | FUNCTION       | ha_duckdb.so   | Write a DuckDB table to a local JSON file              |
| DUCKDB_EXPORT_DATABASE | FUNCTION       | ha_duckdb.so   | Export the whole DuckDB database to a local directory  |
| DUCKDB_CHECKPOINT      | FUNCTION       | ha_duckdb.so   | Run CHECKPOINT and report the database file size       |
| DUCKDB_ANALYZE         | FUNCTION       | ha_duckdb.so   | Run ANALYZE on all DuckDB tables or on one table       |
| DUCKDB_FILE_SIZE       | FUNCTION       | ha_duckdb.so   | Return the size in bytes of the DuckDB database file   |
| DUCKDB_SETTING         | FUNCTION       | ha_duckdb.so   | Return the value of a DuckDB setting                   |
| DUCKDB_LOADED_EXTENSIONS | FUNCTION     | ha_duckdb.so   | List the loaded DuckDB extensions                      |
+------------------------+----------------+----------------+----------------------------------------------------------+
```

(`QUACK_BRIDGE_TEST` is also registered but is for the test suite only.)

# USAGE

## Creating and querying DuckDB tables

```sql
CREATE TABLE analytics.events (
  id       BIGINT PRIMARY KEY,
  user_id  BIGINT,
  amount   DECIMAL(10,2),
  moment   DATETIME
) ENGINE=DuckDB;

INSERT INTO analytics.events VALUES
  (1, 10, 19.99, '2026-01-03 10:00:00'),
  (2, 10, 5.00,  '2026-01-04 11:00:00'),
  (3, 20, 42.50, '2026-01-05 12:00:00');

SELECT user_id, SUM(amount) AS total, COUNT(*) AS n
  FROM analytics.events
 GROUP BY user_id
 ORDER BY total DESC;
```

The `SELECT` is pushed down and executed by DuckDB's vectorized engine; `INSERT`/`UPDATE`/`DELETE` go through DuckDB's columnar storage.

## Cross-engine joins

A single query can combine `ENGINE=DuckDB` tables with tables from other engines (e.g. InnoDB). The whole query — `WHERE`, `JOIN`, `GROUP BY`, `ORDER BY` — is pushed to DuckDB; the non-DuckDB rows are produced on demand through the normal MariaDB pipeline.

```sql
SELECT d.id, d.amount, i.name
  FROM analytics.orders d          -- ENGINE=DuckDB
  JOIN inventory.products i        -- ENGINE=InnoDB
    ON d.product_id = i.id
 WHERE d.amount > 1000;
```

No separate ETL copy is required for the join.

## Loading and exporting data

Load Parquet/CSV/JSON (local or remote) into a DuckDB table, and export a DuckDB table or the whole database back out. Each loader returns the number of rows loaded; each exporter the number of rows written.

```sql
-- Load a remote Parquet file into a DuckDB table
SELECT DUCKDB_LOAD_PARQUET('analytics.trips',
         's3://nyc-tlc/trip-data/yellow_tripdata_2024-01.parquet');

SELECT DUCKDB_LOAD_CSV('analytics.co2', '/data/owid-co2.csv');
SELECT DUCKDB_LOAD_JSON('analytics.logs', '/data/events.json');

-- Export
SELECT DUCKDB_EXPORT_PARQUET('analytics.trips', '/tmp/trips.parquet');
SELECT DUCKDB_EXPORT_CSV('analytics.trips', '/tmp/trips.csv');
SELECT DUCKDB_EXPORT_JSON('analytics.trips', '/tmp/trips.json');
SELECT DUCKDB_EXPORT_DATABASE('/tmp/duckdb-dump');
```

Remote URLs (`https://`, `s3://`, ...) require the engine to be built with DuckDB's `httpfs` extension. File access is governed by the engine's privilege and path rules — see [docs/security-model.md](https://github.com/drrtuy/duckdb-engine/blob/foundry/docs/security-model.md).

## Maintenance and inspection

```sql
SELECT DUCKDB_CHECKPOINT();     -- CHECKPOINT; use DUCKDB_CHECKPOINT(1) to FORCE
SELECT DUCKDB_ANALYZE();        -- ANALYZE all tables, or DUCKDB_ANALYZE('db.table')
SELECT DUCKDB_FILE_SIZE();      -- size of duckdb.db in bytes
SELECT DUCKDB_SETTING('threads');
SELECT DUCKDB_LOADED_EXTENSIONS();
```

## run_in_duckdb()

Execute an arbitrary SQL statement directly in DuckDB and get the result as a string. This is an administrative escape hatch and is **disabled by default**; enable it with `duckdb_allow_run_in_duckdb=ON`.

```sql
SET GLOBAL duckdb_allow_run_in_duckdb = ON;
SELECT RUN_IN_DUCKDB('SELECT version()');
```

## Notes and limitations

- `DECIMAL` precision is limited to 38 digits (DuckDB's maximum); wider MariaDB DECIMALs fail on DDL conversion.
- DuckDB enforces strict `GROUP BY` even when MariaDB's `sql_mode` would allow non-aggregated columns.
- `XA PREPARE` and table partitioning (`PARTITION BY`) are not supported by the engine.
- Some MariaDB functions have no DuckDB equivalent and are not pushdown-compatible; execution then falls back to MariaDB's row interface, which is not guaranteed to succeed.

See the [README](https://github.com/drrtuy/duckdb-engine#current-limitations) for the full list.
