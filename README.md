# DuckDB Storage Engine for MariaDB

A pluggable storage engine that brings [DuckDB](https://github.com/duckdb/duckdb)'s columnar analytical engine inside [MariaDB Server](https://github.com/MariaDB/server).

Create a table with `ENGINE=DuckDB` and analytical queries against it are executed through DuckDB's columnar vectorized engine — no ETL pipelines, no separate cluster, no additional protocols. One server, one SQL interface, the familiar `mariadb` client.

## Use Cases

- **HTAP (Hybrid Transactional/Analytical Processing)** — InnoDB handles OLTP, DuckDB handles analytics, both in the same database.
- **Ad-hoc analytical queries** — complex joins, aggregations, subqueries, and window functions over large datasets without exporting data to a separate system.
- **Eliminating ETL complexity** — no need for a dedicated analytical cluster or data movement pipelines; the analytical engine runs in-process.

## Roadmap

- **Analytical GIS** — deliver geospatial analytics via DuckDB's Spatial extension.
- **Faster HTAP over InnoDB-only data** — run queries against InnoDB-only data through DuckDB's vectorized execution.
- **Partial query pushdown** — implement a derived handler to push parts of complex queries down into DuckDB.
- **Data lake access** — reach data lake protocols and formats via DuckDB extensions.

## Performance

TPC-H Scale Factor 10 (~11 GB raw data, 86.6M rows total, ~60M in `lineitem`).

**Hardware / environment:** Intel Core i7-13700H (14 cores / 20 threads), 64 GB RAM, NVMe SSD (ext4). MariaDB 11.4.14 with embedded DuckDB v2.0.0, default `duckdb_memory_limit`, `threads=20`. Single warm run (`tpch/run_all.sh`); numbers stable to ~±15%.

| Metric | Result |
|---|---|
| Data loading (Parquet via `read_parquet()`) | 33 seconds |
| All 22 TPC-H queries | **3.75 seconds** total |

### Per-query latency (seconds, warm)

| Query | Time | Query | Time | Query | Time |
|---|---:|---|---:|---|---:|
| q01 | 0.208 | q09 | 0.353 | q17 | 0.108 |
| q02 | 0.066 | q10 | 0.305 | q18 | 0.335 |
| q03 | 0.153 | q11 | 0.059 | q19 | 0.142 |
| q04 | 0.140 | q12 | 0.138 | q20 | 0.131 |
| q05 | 0.130 | q13 | 0.462 | q21 | 0.227 |
| q06 | 0.064 | q14 | 0.109 | q22 | 0.095 |
| q07 | 0.129 | q15 | 0.089 | **Total** | **3.75** |
| q08 | 0.135 | q16 | 0.170 | | |

Each query also pays a small fixed cost (~40 ms) for client connect and pushdown setup — noticeable on the cheapest queries, negligible on the heavy analytical ones. See [`docs/tpch_sf10_duckdb_v2_benchmark.md`](docs/tpch_sf10_duckdb_v2_benchmark.md) for the comparison with DuckDB v1.5.2 (4.30 s total), and [`docs/tpch_sf10_query_benchmark.md`](docs/tpch_sf10_query_benchmark.md) and [`docs/tpch_sf10_ingestion_benchmark.md`](docs/tpch_sf10_ingestion_benchmark.md) for the v1.5.2 methodology.

## Tutorials

Step-by-step guides for loading and analyzing open datasets with the DuckDB storage engine:

- [NYC Taxi Trips](docs/tutorials/nyc-taxi-trips.md) — loading Parquet via `run_in_duckdb()`, then cross-engine joins between `ENGINE=DuckDB` and `ENGINE=InnoDB` tables. Follows the ClickHouse taxi tutorial.
- [OWID CO₂ Emissions](docs/tutorials/owid-co2-emissions.md) — loading a CSV dataset and running aggregations and window functions.

## How It Works

DuckDB is an in-process analytical database. Its performance rests on three pillars:

- **Columnar storage** — minimizes unnecessary data reads.
- **Vectorized execution** — processes data in batches for maximum CPU cache efficiency.
- **Parallelism** — leverages all available processor cores.

Tables created with `ENGINE=DuckDB` store data in DuckDB's native format. InnoDB and DuckDB tables coexist in the same database.

MariaDB still parses, resolves, and authorizes the client statement first. SELECT/source pushdown then uses DuckDB's `mariadb` PEG dialect and an AST handoff, not SQL text rewriting. "One parse" means one DuckDB parse of the forwarded source, not removal of MariaDB parsing or of generated internal SQL parsing. The select/unit factories in `ha_duckdb_pushdown.cc` guard the original source via `extract_source_query()`. For supported read-only user variables, `prepare_user_variable_statement()` in that file snapshots MariaDB values and calls `parse_mariadb_statement()` (`runtime/mariadb_dialect.cc`) in the factory; other eligible statements are parsed when `ha_duckdb_select_handler::init_scan()` calls `duckdb_stream_mariadb_query()` (`runtime/duckdb_query.cc`). The parser helper scopes `CurrentDialectSetting::SetLocal()` / `ResetLocal()`, calls `ExtractStatements()` once, and requires exactly one SELECT. A factory-retained AST is submitted without another parse. The base dialect is restored before `Submit(AST)`: no top-level rewrites, requoting, or text retries. Dialect selection uses no SQL `SET`/`RESET` or per-query grammar compilation. The dialect is registered and warmed by `DuckdbManager::Initialize()` (`runtime/duckdb_manager.cc`).

```text
Original SELECT/source → lexical guard → DuckDB mariadb PEG → SELECT AST
                                         base restored → Submit(AST) → streamed rows
Factory refusal → normal MariaDB row interface (success is not guaranteed)
Late parse/bind/execute error → error, no fallback
```

This is a fixed-profile dialect, not full MariaDB `sql_mode` semantics. Direct UPDATE/DELETE still use guarded, requoted text; generated DDL/DML and `run_in_duckdb()` remain on the base DuckDB dialect. See [`docs/security-model.md`](docs/security-model.md) for the forwarding boundary and remaining external-access gap.

### User variables and handler fallback

Eligible SELECTs can use read-only session variables, including a canonical
calendar string compared with a temporal column. For example, for an
`ENGINE=DuckDB` table `analytics.events` with a `DATETIME` column `moment` in an
eligible UTF-8 session:

```sql
SET @clean_moment = '2024-01-03 00:00:00';
SELECT COUNT(*) FROM analytics.events WHERE moment < @clean_moment;
SHOW WARNINGS;
```

Values become typed AST constants, not interpolated SQL text. Signed/unsigned
integers, finite DOUBLE, DECIMAL fitting 38 digits, NULL, binary values, and
supported UTF-8/ASCII text are admitted only when the surrounding expression is
also supported. This is not unrestricted support for every use of `@var`.
Assignments (`@x := expr`), routines/UDFs, prepared execution and unsupported
value/collation/coercion cases remain on MariaDB's row interface. See the
[compatibility matrix](docs/mariadb-duckdb-incompatibilities.md#user-variables)
for exact limits.

Actual SELECT/source handler fallback emits one Warning 1105 per query, e.g.:

```text
DuckDB: falling back to MariaDB row-by-row execution (user variables or side effects)
```

Inspect `SHOW WARNINGS` immediately after the statement. A factory refusal that
does not result in a table scan need not emit a warning. Handler scans now use
independent native DuckDB storage cursors in the THD transaction, rather than
materializing a full `SELECT *` result. This supports interleaved handler scans
and writes without competing SQL result streams, but can still be much slower
than analytical pushdown. Chunk payloads, storage pins, other sessions and
MariaDB's own buffers still consume memory: neither this change nor
`duckdb_memory_limit` is a hard cap on the whole server's RSS, and fallback does
not add support for every row-interface plan. See
[architecture](docs/architecture.md#path-5-table-scan-fallback-rnd_).

## Building

The engine is built outside the MariaDB server tree against an installed MariaDB plugin SDK (`find_package(mariadb-plugin)`, MDEV-40608). DuckDB is built from the `third_parties/duckdb` submodule via `ExternalProject_Add`, currently pinned to `8d78114e90a5` (v2.0.1).

### Prerequisites

A MariaDB installation that provides both the server and the Development component (`share/cmake/mariadb-plugin/`), of the same version, under one prefix. Either:

- the `MariaDB-devel` (RPM) or `libmariadb-dev` (DEB) package of a MariaDB release that includes MDEV-40608, or
- a server built from source and installed together with the Development component, e.g. `cmake --install <server-build> --component Development`.

The plugin is ABI-bound to the server it was built against: `build.sh` refuses to install it into a server whose version differs from the SDK's.

Remote file access (`https://`, `http://`, `s3://`) comes from DuckDB's `httpfs` extension, which is fetched at build time and linked statically. It needs the OpenSSL and libcurl development packages (`openssl-devel libcurl-devel` / `libssl-dev libcurl4-openssl-dev`, installed by `build.sh -D`); without them, or with `-DWITH_DUCKDB_HTTPFS=OFF`, the engine is built without it.

### Build and install

```bash
git clone --recurse-submodules git@github.com:drrtuy/duckdb-engine.git
cd duckdb-engine

# Install build dependencies (requires root)
./build.sh -D

# Build only (into ./build)
./build.sh -t RelWithDebInfo -c

# Build, install into the server, keep the existing datadir and start the server
./build.sh -t RelWithDebInfo -n -S
```

Without `-n`, `build.sh` deletes and re-initializes the datadir (`/var/lib/mysql` by default).

`cmake --install` puts `ha_duckdb.so` into the server plugin directory, `duckdb.cnf` into the server's additional config directory and the MTR suite into `<mariadb-test>/plugin/duckdb`. If the server does not read that config directory, load the engine with `INSTALL SONAME 'ha_duckdb';`.

Paths and layout:

| Option | Default | Meaning |
|---|---|---|
| `--mariadb-prefix <dir>` | `/usr` | MariaDB installation with the Development component; used as `CMAKE_PREFIX_PATH` and as the server prefix |
| `--build-dir <dir>` | `./build` | Plugin build directory |
| `--datadir <dir>` | `/var/lib/mysql` | Server data directory |
| `--layout DEB\|RPM\|STANDALONE` | `RPM` for `-p rpm`, `STANDALONE` for `-p tgz`, otherwise `DEB` | Install layout of the server; must match it, otherwise the plugin lands where the server does not look for it |

Run `./build.sh -h` for the full list of options.

### Build packages

```bash
./build.sh -t RelWithDebInfo -p rpm   # Rocky/Fedora/Amazon Linux
./build.sh -t RelWithDebInfo -p deb   # Debian/Ubuntu
./build.sh -t RelWithDebInfo -p tgz
```

### Tests (MTR)

`run_mtr.sh` runs the suite with the installed MTR (`<prefix>/share/mariadb/mariadb-test`, override with `--mtr-dir`) against the installed engine, so run `build.sh` without `-c` first. Source tests are copied into the installed suite before each run, and `-r` copies recorded results back to `mysql-test/duckdb/r/`.

```bash
./run_mtr.sh create_table_column      # one test
./run_mtr.sh user_variables
./run_mtr.sh streaming_select
./run_mtr.sh -r create_table_column   # run and record
./run_mtr.sh -a                       # all tests
./run_mtr.sh -a -e                    # all tests against a running server
```

### Standalone dialect tests

The `mariadb_dialect_test` target is excluded from the default build (`runtime/CMakeLists.txt`). With the build prerequisites above, build and run it without installing the plugin or starting MariaDB:

```bash
cmake -S . -B build
cmake --build build --target mariadb_dialect_test -j 4
./build/runtime/mariadb_dialect_test
./build/runtime/mariadb_dialect_test --benchmark  # warmed parser-only p50/p95/p99
```

The standalone tests cover lexical preflight, single-parse AST handoff, and paired grammar/AST/result checks. Integration regressions include `duckdb_lexical_guard` and `duckdb_peg_pushdown`. Local RelWithDebInfo verification on 2026-11-10 passed all 57 enabled MTR runs (including replication combinations), with one debug-only skip and 24 disabled tests. This working-tree result includes separately updated DuckDB-pin expected results; it is not full security or release-readiness evidence. Release performance work remains: concurrency, end-to-end p95/p99 latency, and a production query corpus. Parser-only timings do not measure those workloads or the old text-rewrite cost.

Local Debug verification on 2026-12-19 (MariaDB 13.2.2, DuckDB v2.0.1) passed
a repeated full MTR run of 80 enabled runs, with three server-debug-only skips;
subsequent targeted variable/coercion tests and the standalone dialect test
also passed. The initial full run had a `now_ok` time-comparison failure that
did not recur; its expectation was not relaxed. This is regression evidence,
not proof of complete compatibility: a separate cross-engine variable probe
exposed a wrong result with `@var` on an external table, fixed since. See the
[verification scope](docs/architecture.md#verification-snapshot-native-scans-and-user-variables).

## Cross-Engine Queries

The engine supports cross-engine joins — a single `SELECT` can combine DuckDB tables with tables from other engines (e.g. InnoDB). When the query planner detects a mix of engines, the `select_handler` does the following:

1. Opens the non-DuckDB tables via MariaDB's handler API and registers them in a thread-local table registry.
2. Derives a per-table predicate from the query's `WHERE` and `ON` (`external_scan_condition()` in `ha_duckdb_pushdown.cc`) and registers it alongside each external table. The scan of that table decides these conditions; see "Conditions" in [`docs/architecture.md`](docs/architecture.md).
3. Pushes the **entire query** — including all `WHERE`, `JOIN`, `GROUP BY`, and `ORDER BY` clauses — down to DuckDB through the MariaDB PEG SELECT AST handoff.
4. `mariadb_replacement_scan()` (`runtime/cross_engine_scan.cc`) redirects non-DuckDB tables to `_mdb_scan`. The session setting `duckdb_cross_engine_ryow` decides how it reads them.

In the default mode, `_mdb_scan` does **not** loop over the handler directly. On its first call it lazily spawns a **cooperative fiber** (stack-switching runtime borrowed from `libmariadb`) running on a dedicated background `THD`. Inside the fiber it builds a synthetic, projection- and predicate-pushed
`SELECT <needed columns> FROM <db>.<table> [WHERE <pushed predicate>]`
and executes it through the **full MariaDB pipeline** (`lex_start` → `parse_sql` in `fiber_scan_func()`, then `handle_select` in `run_synthetic_select()`, `runtime/fiber_scan.cc`). The predicate is printed with `COND::print()` in `external_scan_condition()` (`ha_duckdb_pushdown.cc`); `build_synthetic_select()` (`runtime/fiber_scan.cc`) builds the synthetic SQL. This SELECT is parsed by MariaDB, not by the DuckDB MariaDB dialect. A custom `select_result_interceptor` (`select_to_duckdb`) converts each result row's `Item`s into a DuckDB `DataChunk`; when a chunk fills (`STANDARD_VECTOR_SIZE`) the fiber **yields** back to DuckDB, which consumes the chunk and resumes the fiber for the next batch.

In the default fiber mode, the external scan runs through `run_synthetic_select()` and uses the **MariaDB optimizer and available access paths** (index range/ref access, etc.); the pushed `WHERE` predicate is evaluated by MariaDB *before* rows reach DuckDB. DuckDB's optimizer reorders joins and runs aggregation/sorting over the streamed rows. RYOW ON intentionally selects a direct `ha_rnd_init` / `ha_rnd_next` scan of the parent's handler, using its transaction and applying filters in DuckDB instead; it is not merely a fallback after a fiber error. This exposes the parent's uncommitted writes but loses external range/index access. See the [mode comparison](docs/architecture.md#pushdown-modes-duckdb_cross_engine_ryow).

This means queries like the following just work:

```sql
SELECT d.id, d.amount, i.name
  FROM analytics.orders d          -- ENGINE=DuckDB
  JOIN inventory.products i        -- ENGINE=InnoDB
    ON d.product_id = i.id
 WHERE d.amount > 1000;
```

DuckDB handles the join, aggregation, and sorting; InnoDB rows are produced on demand by a fiber-driven MariaDB query by default, or by the parent handler in direct RYOW mode. No separate ETL copy is required for the join.

## Current Limitations

- **DECIMAL precision > 38** — DuckDB supports up to 38 digits; wider MariaDB DECIMALs will fail on DDL conversion.
- **Some MariaDB functions are yet not pushdown-compatible** — `GROUP_CONCAT()`, `DATE_FORMAT()`, `JSON_CONTAINS()`, `FOUND_ROWS()`, `LAST_INSERT_ID()`, and a few others have no DuckDB equivalent or differ in syntax. Factory refusal leaves execution to MariaDB's normal row interface, which is not guaranteed to succeed. Once pushdown is accepted, a late parse, bind, or execution error is returned to the caller; incompatible functions do not trigger an error-time fallback.
- **Strict GROUP BY** — DuckDB rejects `SELECT` columns not in `GROUP BY` and not aggregated, even when MariaDB's `sql_mode` allows it.
- **A failed statement can end the transaction** — a batched `INSERT` finds a duplicate key only when the batch is written: at the latest when a statement reads that table, or at `COMMIT`. After an error inside DuckDB other than a conflict, also in a `SELECT`, every later statement that uses DuckDB tables fails until `ROLLBACK`, reads included. A failed statement that has already written to DuckDB does the same if the transaction changed DuckDB tables before. `COMMIT` then returns an error: the earlier changes in DuckDB are lost.
- **`UPDATE` of a primary key** — when the server updates row by row in a batch (row-based logging or a trigger on the table, with `duckdb_dml_in_batch=ON`), refused if a row takes a key that another row of the statement still has: swaps always, shifts such as `id = id + 1` depending on the order in which the rows are stored. Use a free key range, or change the rows in separate statements. Taking the key of a row whose key the statement does not change is reported when the batch is written, which can be at `COMMIT`; the whole transaction is then rolled back, other engines included. A table created with `duckdb_ignore_pk=ON` has no such check: there a batched `UPDATE` that changes keys can still lose rows, as before. One that leaves the keys as they are does not merge rows with the same key.
- **Statements that meet a taken key** — `INSERT IGNORE`, `REPLACE`, `ON DUPLICATE KEY UPDATE`, `LOAD DATA` with `IGNORE` or `REPLACE` and `UPDATE IGNORE` treat a taken key as InnoDB does only on a table whose single `UNIQUE` key is a primary key of one integer column; it may have other, non-unique keys. On every other table (no primary key, a text or composite primary key, or a second `UNIQUE` key) they are not implemented: a taken primary key is an error for them as for `INSERT`, except for a `REPLACE` whose row joins a batch that already holds `UPDATE`s or `DELETE`s of the table: it replaces the row, and a secondary `UNIQUE` key is not checked. On the supported tables the statement is refused if more than one stored row has the key, which needs `duckdb_ignore_pk=ON`. A plain `INSERT` that loses a key to another transaction does not wait for it: it gets an error. `REPLACE`, `INSERT IGNORE` and `ON DUPLICATE KEY UPDATE` fail with error 1062 where InnoDB would replace, skip or update the row, if a plain `INSERT` of the key committed after their transaction's snapshot; a transaction that had already changed DuckDB tables then has to be rolled back. Each row that meets a taken key costs about 1 to 3 milliseconds, and a single-row `REPLACE` of one about 10. New keys are first looked up in the primary key index. On a table of 1 million rows, in CPU time and compared with a plain `INSERT`, that is about level for single-row statements with autocommit, up to 20% more for 1000 rows, up to 30% more for 100000 rows, and in an open transaction up to 40% more for small statements (a few milliseconds over 200 of them) and up to 60% more for 100000 rows. A table created with `duckdb_ignore_pk=ON` has no index to look in: there each new key can cost a query, more than 30 times the CPU of a plain `INSERT` for single-row statements (see [`docs/architecture.md`](docs/architecture.md#statements-that-meet-a-taken-key)). `INSERT IGNORE` does not skip a row that violates a `FOREIGN KEY`.
- **Rows changed by another transaction** — an `UPDATE`, `DELETE`, `REPLACE`, `INSERT ... ON DUPLICATE KEY UPDATE` or `INSERT IGNORE` (the last three on the tables named above) waits for the other transaction, up to `duckdb_lock_wait_timeout` seconds (50) and then gets error 1205, only if its own transaction holds nothing yet, as with autocommit. Otherwise, and from the second row of a multi-row `REPLACE` or upsert, it gets error 1213 at once and the whole transaction is rolled back. When the server changes rows one by one, as with row-based logging or `ORDER BY`, an `UPDATE` or `DELETE` waits for all the rows it matches before it changes the first; with `LIMIT` and no `ORDER BY` only for the first. There, one whose `WHERE` does not give the first primary key column a value holds the whole table against other changes of its rows while it runs, if nobody else holds a claim in the table. In the multi-table form, or if it reads another table, it does not wait at all: a row that another transaction holds then gives error 1213. InnoDB waits in all these cases (see [`docs/architecture.md`](docs/architecture.md#rows-changed-by-other-transactions)).
- **XA transactions** — `XA PREPARE` is not supported by the engine.
- **Query cache** — queries reading `ENGINE=DuckDB` tables are not cached in the MariaDB query cache (`HA_CACHE_TBL_NOCACHE`).
- **Table partitioning** — `CREATE TABLE ... PARTITION BY` and converting a DuckDB table with `ALTER TABLE ... PARTITION BY` are not supported; the engine declares `HTON_NO_PARTITION`.
- **Collations** — MariaDB UCA-based collation rules are approximated via DuckDB's built-in `NOCASE`/`NOACCENT` collations for UTF-8 charsets; non-UTF8 charsets fall back to binary comparison. See [`docs/collation-mapping.md`](docs/collation-mapping.md) for the full mapping and known gaps.
- **Cross-engine scan is yet single-threaded** — each external (non-DuckDB) table is produced by one fiber or direct handler cursor. Both modes use `MdbScanGlobalState::MaxThreads() == 1` (`runtime/cross_engine_scan.cc`); only the DuckDB side of the query is parallelized.
- **CHAR values stored with padding** — with `PAD_CHAR_TO_FULL_LENGTH` in `sql_mode`, earlier versions stored and compared `CHAR` values with their padding, and rows stored that way are no longer matched by their `CHAR` values. Repair such a table before the first change to it: `ALTER TABLE t ENGINE=DuckDB, ALGORITHM=COPY`. A table with `AUTO_INCREMENT` or foreign keys cannot be copied. There, delete the rows that were already added twice, then run `UPDATE t SET c = RTRIM(c)` for its `CHAR` columns in a session with statement-based logging, on a table without an `UPDATE` trigger. If a foreign key uses the `CHAR` column itself, save the child rows and delete them first, update the parent, then insert them again.
- **ALTER COLUMN DROP DEFAULT** — not propagated to DuckDB catalog.
- **Names** — DuckDB compares database, table and view names without case. A second DuckDB table whose name differs only in case is refused, also when a dump with such a pair is restored, and so is `ALTER TABLE ... ALGORITHM=COPY` that only changes the case of a table name.
- **`#mdb_` columns** — column names starting with `#mdb_` are reserved. `CREATE TABLE`, also `LIKE` and from a dump, and a copying `ALTER TABLE` of a table that has one are refused; `ALTER TABLE ... RENAME COLUMN` changes the name; on a table with `AUTO_INCREMENT` it fails, and only `DROP COLUMN` works.
- **Primary keys** — `duckdb_ignore_pk=OFF` (default) includes the declared `PRIMARY KEY` constraint in generated DuckDB DDL. `SET GLOBAL duckdb_ignore_pk=ON` omits it for subsequently created or rebuilt tables; changing the variable alone does not add or remove constraints on existing tables. `duckdb_require_primary_key` independently controls whether MariaDB DDL must declare a key. Adding, dropping, or replacing a primary key requires `ALGORITHM=COPY` (not supported on existing `AUTO_INCREMENT` tables), and so does dropping a column that stands before a primary key column, which DuckDB cannot do in place; prefix primary keys are rejected unless `duckdb_ignore_pk=ON`. DuckDB compares `PRIMARY KEY` values by bytes, so a key with a case- or accent-insensitive string column is enforced by a unique index `mdb_pk_<table>` over `lower()`/`strip_accents()` of those columns instead of the constraint; the index is rebuilt by every in-place `ALTER TABLE` and `RENAME TABLE` of such a table, cannot be referenced by a `FOREIGN KEY`, and follows DuckDB's `NOCASE`/`NOACCENT` rules rather than MariaDB's UCA weights (see [`docs/collation-mapping.md`](docs/collation-mapping.md)). A key can have 3072 bytes, as in InnoDB. Rebuilding an ignored-PK table with `OFF` fails if existing rows contain duplicate keys. With `ON`, row-by-row updates/deletes still locate rows by the declared key and can affect multiple duplicates, and statements that look a row up by that key or need to read a row again to change it are refused. Other indexes remain ignored: a plain `INSERT` or `UPDATE` does not check a secondary `UNIQUE` key. When a row is written, a conflict with another transaction is error 1213, which rolls the transaction back, and a duplicate key is error 1062; `TRUNCATE` and DDL that does not copy rows keep error 1296. 1062 comes from a statement that finds the duplicate itself: with autocommit, with `duckdb_dml_in_batch=OFF`, or in an `UPDATE` of a key that is not buffered or that the engine refuses. In a longer transaction buffered rows are checked later, at `COMMIT` or at a statement that writes them, and that is error 1296; it loses the transaction if earlier statements of it changed DuckDB tables. Every error that DuckDB finds only in its own commit is 1296: other engines may have committed already, for example the rows of an `AFTER` trigger in InnoDB. DuckDB does not wait for another transaction's uncommitted `DELETE`: an `INSERT` of that key is a duplicate at once, where InnoDB waits. The key value of 1062 is read from DuckDB's message: for a case- or accent-insensitive key it is in lower case without accents, and several columns, or a value with `, ` or `: `, can be shown inexactly. For `INSERT IGNORE`, `REPLACE` and `ON DUPLICATE KEY UPDATE` see "Statements that meet a taken key".
- **Statements that MariaDB runs row by row** — an `UPDATE` of several tables or of a join view is refused with `ORDER BY` or `LIMIT`, and so is an `UPDATE` or `DELETE` that writes the same table through two aliases. Rows are looked up by key only where DuckDB compares the primary key as MariaDB does. An `UPDATE`, a `DELETE`, or a row-by-row `SELECT` that MariaDB sorts by row position or with a `LIMIT`, or whose semi-join MariaDB deduplicates, that starts while a full checkpoint runs waits for it to finish, and `KILL` does not end that wait. See [`docs/architecture.md`](docs/architecture.md#path-5-table-scan-fallback-rnd_).
- **Tables without a primary key** (allowed only with `duckdb_require_primary_key=OFF`) — row-by-row `UPDATE`/`DELETE` and row events change exactly the row that MariaDB has read, also among equal rows and with NULL values. Tables with a column named `rowid` or an `INET4`/`INET6` column are the exception. So are tables without a declared primary key whose `NOT NULL UNIQUE` key MariaDB takes for one: DuckDB does not enforce it, and statements that have to read a row again by position or key stay refused. Each row event looks for its row in the whole table. See [`docs/architecture.md`](docs/architecture.md#path-3-row-by-row-dml).
- **Row-based replication into DuckDB tables requires `binlog_row_image=FULL` on the master** (the default). A replica rejects `UPDATE` events with a partial after-image (`MINIMAL`, `NOBLOB`, `FULL_NODUP`) instead of filling the missing columns with defaults. The replica does not detect missing or conflicting rows (`slave_exec_mode=STRICT` is not enforced) and is not crash-safe. See [`docs/architecture.md`](docs/architecture.md#path-3a-row-based-replication-apply).
- **Timezone propagation** — `TIMESTAMP` columns are stored as `TIMESTAMPTZ`; timezone must be set consistently between MariaDB and DuckDB contexts to avoid shifts.

See [`docs/mariadb-duckdb-incompatibilities.md`](docs/mariadb-duckdb-incompatibilities.md) for a detailed compatibility matrix.

## License

This project is licensed under the GNU General Public License v2. See [COPYING](COPYING) for details.

DuckDB itself is licensed under the MIT License.

## Acknowledgments

**Alibaba and the AliSQL Project** — A special thank you to Alibaba and their engineering team for open-sourcing [AliSQL](https://github.com/alibaba/AliSQL). AliSQL is a MySQL branch developed at Alibaba Group and extensively used in their production infrastructure. The December 2025 open-source release of AliSQL 8.0 included integration of DuckDB as a native storage engine, providing a valuable reference implementation and validating the viability of embedding DuckDB inside a MySQL-compatible server. The DuckDB Engine for MariaDB draws heavily on this experience.

**The DuckDB Project** — None of this would be possible without the remarkable work of the [DuckDB team](https://github.com/duckdb/duckdb). DuckDB has grown from an academic research project into one of the most impressive analytical engines available today — fast, embeddable, dependency-free, and released under the permissive MIT License. Its clean C++ codebase and well-defined embedding API are what make integrations like this one feasible.
