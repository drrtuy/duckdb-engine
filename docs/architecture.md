# MariaDB ↔ DuckDB Storage Engine: Architecture

## Overview

DuckDB is embedded into MariaDB as a **storage engine plugin** (`ha_duckdb`). MariaDB owns metadata (`.frm` files), client SQL parsing/resolution/authorization, the row-interface plan, and the client protocol. DuckDB parses eligible forwarded source through the `mariadb` PEG dialect, then owns its binding/optimization, columnar execution, data storage, and MVCC transactions. The two systems communicate through MariaDB's handler API and the `select_handler` pushdown interface.

```
┌───────────────────────────────────────────────────────────┐
│                     MariaDB Server                        │
│                                                           │
│  SQL Parser → Optimizer → Executor                        │
│       │            │          │                            │
│       │     ┌──────┘          │                            │
│       │     │  select_handler │  handler API               │
│       │     │  (pushdown)     │  (row-by-row)              │
│       ▼     ▼                 ▼                            │
│  ┌─────────────────────────────────────────┐              │
│  │        ha_duckdb  (storage engine)      │              │
│  │                                         │              │
│  │  DDL convertors ──┐                     │              │
│  │  DML convertors ──┴── SQL generation    │              │
│  │  select_handler ── dialect → AST       │              │
│  │                                         │              │
│  │  DuckdbThdContext (per THD)             │              │
│  │   └─ duckdb::Connection                 │              │
│  │       └─ transaction, session state     │              │
│  │                                         │              │
│  │  DuckdbManager (singleton)              │              │
│  │   └─ duckdb::DuckDB instance            │              │
│  │       └─ catalog, buffer pool, WAL      │              │
│  └─────────────────────────────────────────┘              │
└───────────────────────────────────────────────────────────┘
```

## Plugin Lifecycle

### Initialization (`duckdb_init_func`)

1. Registers handlerton callbacks: `create`, `commit`, `rollback`, `close_connection`, `drop_database`, `create_select`, `create_unit`.
2. `DuckdbManager::CreateInstance()` / `Initialize()` (`runtime/duckdb_manager.cc`) register the statically linked extensions and the `mariadb` dialect, then open `duckdb.db` in the MariaDB datadir.
3. A temporary connection warms the dialect by calling `parse_mariadb_statement(..., "SELECT 1")` (`runtime/mariadb_dialect.cc`). It restores the base dialect before generated initialization SQL. All per-THD connections reuse the compiled grammar; compilation failure fails initialization.
4. Registers SQL macros for MySQL compatibility (`adddate`, `datediff`, `curdate`, `convert_tz`, `substring_index`, `strcmp`, etc.) and C++ UDFs via `register_mariadb_compat_functions()` (`runtime/duckdb_mysql_compat.cc`) and `register_mariadb_time_zone_functions()` (`runtime/duckdb_mariadb_tz.cc`).
5. Registers cross-engine scan infrastructure: `_mdb_scan` table function + replacement scan callback, then locks the DuckDB configuration with an explicit changeable-setting allowlist. This does not disable external file access; see [security-model.md](security-model.md).

### Shutdown (`duckdb_deinit_func`)

`quack_pre_shutdown()` (`ha_duckdb_quack.cc`) stops Quack and calls
`duckdb_stop_cdc()` (`duckdb_plugin_api.cc`) before shared server SQL infrastructure
is torn down. A temporary plugin-manager reference pins a compatible optional
`DUCKDB_CDC` consumer while its `stop_and_join` callback drains its workers and
closes local SQL sessions. `duckdb_deinit_func()` (`ha_duckdb.cc`) repeats the stop
as a fallback before `DuckdbManager::Cleanup()` destroys the only DuckDB instance.
Hot replacement/unload is not a supported lifecycle.

### Engine SDK and optional CDC consumer

The engine builds and packages without CDC sources or Connector/C. Its public
engine-side implementation owns staging, native decoding, checkpoints and online
compaction. The optional daemon is built and released from a separate repository.

The installed SDK contains `include/duckdb-engine/duckdb_plugin_api.h` and a
relocatable `duckdb-engine` CMake package exporting `duckdb-engine::sdk`,
`DUCKDB_ENGINE_PLUGIN_VERSION` and `DUCKDB_ENGINE_SERVER_VERSION`. This release is
`2.0.1-3` with plugin API 10 (`;duckdb-api=10`), the first release with API 10: it
appends `stage_report` to `duckdb_engine_api_v1`. The `2.0.1-2` build carried API 9
and was not released. Both plugin descriptors remain STABLE. Consumers must match
the full plugin release, server SDK and ABI, and validate metadata before reading
the extended plugin `info` structure. The `duckdb_engine_api_v1` name is historical,
not ABI version 1.

Upgrade: the DT (data transfer) plugin `duckdb_cdc.so` passes its full release
string (`2.0.1-3;duckdb-api=10`) to the engine in its own init. MariaDB initializes
daemon plugins before storage engines, so a DT plugin built for API 9 fails there,
logs "incompatible DUCKDB engine version, API tag or descriptor" and is not loaded;
the engine starts normally without it. Install and upgrade the engine, its SDK and
the DT plugin together, from the same release and for the same MariaDB server
version.

The SDK's `duckdb_apply_release_version(target)` packaging adapter is called after
`MARIADB_ADD_PLUGIN` in the consumer's MariaDB SDK project. The consumer supplies
its own `DUCKDB_PLUGIN_VERSION` and numeric `DUCKDB_PLUGIN_CMAKE_VERSION`, and must
check them against the exported engine release/server values. This adapter uses
MariaDB's package macros and the author/description from that plugin declaration;
it is not a standalone replacement for `find_package(mariadb-plugin)`.

`duckdb_plugin_api.cc` implements the C boundary. DuckDB C++ objects and allocation
ownership never cross it: native/checkpointer handles must be released by their
matching engine destroy/stop functions. Callback context stays valid until the
checkpointer is stopped; report/error pointers are borrowed for the duration of
the callback. `catalog_snapshot` uses caller-owned buffers and returns the required
byte count without a partial write when capacity is insufficient. Its payload is
length-prefixed N/V cells, not a NUL-terminated string. Stage/native error buffers
are bounded and NUL-terminated when supplied; their return conventions differ
from the `duckdb_api_result` values used by catalog snapshots and compaction.
`native_prepare` returns 1 for prepared input, 0 for fallback, and -1 for errors.
Worker/merge state is thread-local; consumers must maintain ordered commits and
stop all calls before engine teardown.

### DT stage path

The DT plugin does not write transferred rows into the target tables one statement
at a time. It hands batches of source row events to the engine, which stages them
and later merges them into the target tables in the same DuckDB transaction that
records the new source position, so the data and the position commit together.

```text
plugin                              engine
------                              ------
row events of batch N
  native_inject (worker threads) ─► staged rows per table, in memory
                                    (fallback path: appender flushes into stage tables)
stage_request_merge(first, last) ─► merge requested on the committer thread

committer transaction
  DELETE checkpoint row ──────────► flush_appenders() runs the merge first; per table:
                                      DELETE target rows whose key was staged
                                      INSERT the last image of each key,
                                        unless that last change was a delete
  INSERT new position
  COMMIT ─────────────────────────► rows and position become visible together
```

Rows staged natively are usually merged with an in-memory winner selection; stage
tables are merged in SQL (`QUALIFY ROW_NUMBER() ... = 1`). While staging, the native
path folds a row into the row staged just before it when both have the same key
(same table, worker and batch); the merge keeps the last image of each key anyway,
so the result is the same with fewer staged rows.
Both staged merges and ordinary batch DML compare text keys by bytes. Keys that
MariaDB tells apart but a DuckDB collation does not (such as `n` and `ñ`) stay
two rows when the target has no conflicting unique index. Cleanup pins the engine's
`cdc_stage` attachment in the transaction that drops the staging tables. It refuses
a different attachment with the same name.
Code: `runtime/dt_native_stage.cc`, `CdcStage` in `runtime/delta_appender.cc`,
`flush_appenders()` in `runtime/duckdb_context.h`.

#### Stage report

What: cumulative timers and counters of the stage path, kept by the engine: flush
and merge time, merge CPU time, staged, deleted and inserted rows, per-phase merge
timers and staging counters (`struct duckdb_dt_stage_report` in
`duckdb_plugin_api.h`).

Why: the merge runs inside the engine, in the committer's `DELETE` of its checkpoint
row, and the fallback stage tables are written by engine appender flushes, so the
plugin cannot time or count either itself.

How: always on. The plugin calls `stage_report()` (plugin API 10, release 2.0.1-3
and later) and publishes the fields as its own status variables, for example
`Duckdb_cdc_merge_us`, `Duckdb_cdc_merge_cpu_us`, `Duckdb_cdc_flush_only_us` and
`Duckdb_cdc_stage_rows`.

Limits:
- Each field is a separate relaxed atomic, so one read is not a snapshot of one
  flush. `last_*`, `flush_keys` and `flush_stage_rows` describe the last flush only.
- The thread CPU clock is read once before and once after each merge.
- Row, key and target counters are added when a merge succeeds, so a failed merge
  and its replay count once. A merge whose transaction fails to commit afterwards
  is still counted. Timers and the staging counters (`stage_chunk_*`,
  `stage_rows_folded`) include failed attempts.

#### Table compaction (vacuum swap)

What: DuckDB does not shrink a table's storage when rows are deleted (see
[space-reclaim.md](space-reclaim.md)). On a target server with steady updates and
deletes the dead rows pile up. The engine's checkpointer can copy one table into a
fresh table (`<name>__cdc_compact`) and swap it in, in one transaction, so the copy
holds only live rows.

How: the variables belong to the DT plugin. With background checkpoints on
(`duckdb_cdc_checkpoint_wal_bytes` above 0), `duckdb_cdc_vacuum_swap=ON` and
`duckdb_cdc_vacuum_every=N` compact one table on every N-th background checkpoint,
between apply batches. With `duckdb_cdc_vacuum_online=ON` a background thread copies
the table from a snapshot (rate limit `duckdb_cdc_vacuum_copy_rows_per_sec`) and the
applier only replays the keys changed since then before the swap.

Choosing a table, per round:
1. Skip a table whose stored rows (`duckdb_tables().estimated_size`, deleted rows
   included) exceed `duckdb_cdc_vacuum_max_table_rows`; it is not scanned. Tables
   with a leftover copy or a recent failed attempt are skipped too. Both modes skip
   tables with separate indexes, including the unique expression index used for
   collated primary keys. The CREATE TABLE statement alone cannot recreate them.
2. Count live rows with `count(*)`; skip it if deleted rows are under
   `duckdb_cdc_vacuum_min_dead_percent` of stored rows.
3. Take the table with the highest dead share whose copy fits into
   the free disk space; otherwise log a warning once per table and try the next.

Limits:
- The space for a copy is twice its bytes in blocks, plus its uncompressed bytes when
  its rows go through the WAL: DuckDB logs a commit of fewer rows than a row group
  (122,880) instead of writing blocks directly. For online copies that is the last
  commit, charged at most the 128 MiB limit of one commit, or the whole copy when the
  average row is so wide that the limit ends every commit early. Uneven row sizes can
  still cause earlier splits that are not charged.
- The bytes in blocks are at most the table's on-disk blocks plus the current WAL
  file (rows not yet written to blocks were all logged to the WAL since the last
  checkpoint; the WAL is shared by all tables). An offline copy that does not go
  through the WAL and fits by that number is started without reading the table.
  Otherwise the live rows are measured: the width of the fixed-size columns times the
  live rows, plus the summed byte length of the text and binary columns. The share of
  live rows is not used, because it says nothing about their size.
- Measuring reads the text and binary columns once. A table that does not fit is
  retried after a growing number of rounds.
- These are estimates: compression of the copy is not predicted and the size of an
  inline primary key index is not counted. If the disk
  still fills up while the copy is written, the original table stays as it was: the
  offline copy is rolled back, the online copy is dropped.
- A table whose size cannot be read is logged once and skipped, not guessed. This
  covers a WAL file whose size cannot be read (a missing file is an empty WAL).
- A table above the row limit is never compacted, however many of its rows are dead.
- A user table that has the name of such a copy keeps its table from being compacted.
- Only one online checkpointer can run at a time; the start of another one fails.
- Online compaction skips a table with a column named `rowid`, with one warning: the
  copy reads by the row id of DuckDB, which such a column hides.
- Offline mode runs on the apply thread: data transfer stops while the tables are
  counted and measured and the chosen one is copied.

---

## Query Processing Paths

### Path 1: SELECT Pushdown (`select_handler`)

Primary path for analytical queries. MariaDB parses, resolves, and authorizes the query; DuckDB receives the **entire eligible SELECT** as a native AST, not rewritten SQL.

```text
MariaDB parse / resolution / authorization
  → hton->create_select / hton->create_unit
    → eligibility + lexical preflight in ha_duckdb_pushdown.cc
      → retain original SELECT/WITH text (or INSERT ... SELECT source tail)
      → for read-only @var candidates:
           validate expressions and snapshot MariaDB values
           parse once under mariadb into typed constants; restore base dialect
           decline eligibility if the candidate cannot be represented safely
      → create ha_duckdb_select_handler, retaining the AST if already parsed
        → init_scan():
           1. Register external tables and per-table WHERE fragments, if any
           2. Configure the per-THD connection under the base DuckDB dialect
           3. Open the interruptible window
           4. If no AST was retained: parse the source once under mariadb,
              require one SELECT AST, and restore base, including on exceptions
           5. Submit(move(AST)); bind / optimize / execute
        → next_row(): Fetch() chunks, convert DuckDB Value → MariaDB Field
        → end_scan(): release stream, clear external registry and interrupt state
```

`ha_duckdb_select_handler::init_scan()` calls `duckdb_stream_mariadb_query()` in `runtime/duckdb_query.cc`, passing any AST retained by the factory. The private `stream_mariadb_query()` helper in that file calls `parse_mariadb_statement()` (`runtime/mariadb_dialect.cc`) only when no AST was supplied, then calls `Connection::Submit(unique_ptr<SQLStatement>)` without rendering the AST. `MariadbDialectScope` in the parser helper uses `CurrentDialectSetting::SetLocal/ResetLocal`, not SQL SET/RESET, and restores the base dialect on success or failure. The handler destructor also clears the registry and interrupt state if the MariaDB framework skips `end_scan()` after a metadata-send failure.

The fixed-profile dialect extends the base PEG grammar with read-only `@var` references, `CONVERT`, REGEXP/RLIKE, parenthesized current-time forms, comma LIMIT, postfix ROLLUP, conditionless JOIN, and parsed-and-ignored SELECT/index hints. Its rules live in `runtime/mariadb_dialect_expression.cc` and `runtime/mariadb_dialect_select.cc`; no top-level text rewrites or identifier requoting remain in this path. Hint syntax acceptance does not imply enforcement of hints or STRAIGHT_JOIN ordering.

An eligibility refusal returns `nullptr` from the factory and leaves execution to MariaDB. A later dialect parse, bind, or execution error is returned to the client: there is no retry with another SQL interpretation. "One parse" means one successful DuckDB parse of the forwarded top-level source; MariaDB parsing, generated internal SQL, and explicitly enabled debug reparse verification are separate.

#### Pushdown eligibility

Both the single-SELECT and whole-unit factories in `ha_duckdb_pushdown.cc`
decline pushdown for:

- statement kinds other than SELECT or INSERT ... SELECT, no participating DuckDB table, or an INSERT ... SELECT with a DuckDB target, ON DUPLICATE KEY UPDATE, or RETURNING;
- a source that fails lexical preflight or cannot be retained as a SELECT/WITH source tail;
- any MariaDB view in the statement's resolved table list; views stay in MariaDB
  rather than being expanded into generated CTE text;
- a query that DuckDB cannot bind or answers differently, see "Left to MariaDB" in
  [`mariadb-duckdb-incompatibilities.md`](mariadb-duckdb-incompatibilities.md);
- `SQL_CALC_FOUND_ROWS` with a row limit in a UNION or with a table of another engine;
- an explicit `FOR SYSTEM_TIME` clause, because DuckDB does not implement
  MariaDB system-versioning syntax;
- an explicit reference to an invisible column, including references in the
  select list, `WHERE`, `HAVING`, `GROUP BY`, `ORDER BY`, join conditions, and
  window `PARTITION BY` / `ORDER BY` specifications;
- a DuckDB table with an `INVISIBLE` column, because DuckDB knows no such
  attribute and `SELECT *` would return the column;
- an external table where a visible column follows an invisible column, because
  `_mdb_scan` can expose only a visible prefix while preserving MariaDB field
  indexes;
- any invisible column on an external table when
  `duckdb_cross_engine_ryow=ON` or when `LOCK TABLES` / prelocked mode forces
  the direct scan; the direct handler scan bypasses the synthetic MariaDB
  SELECT that handles hidden metadata and implicit conditions.

With `duckdb_cross_engine_ryow=OFF`, trailing invisible columns are supported:
`_mdb_scan` exposes only the visible prefix, while MariaDB applies implicit
system-versioning conditions inside the synthetic external-table SELECT.
Automatically generated system-versioning field references do not count as
explicit references.

Returning no select handler makes MariaDB use its regular execution path; that
fallback can itself reject a mixed-engine plan if it requests an unsupported
DuckDB handler operation.

Both factories call `prepare_user_variable_statement()` in
`ha_duckdb_pushdown.cc`. MariaDB marks ordinary `@var` reads as well as genuine
side effects with `UNCACHEABLE_SIDEEFFECT`; the helper distinguishes supported
constant reads instead of clearing that flag. It rejects expression-form
assignments through `LEX::set_var_list` and file-output statements through
`LEX::exchange`. Candidates carrying the side-effect flag must contain fixed,
query-constant `Item_func_get_user_var` reads and pass the conservative expression
checks below. A flag with no supported reads is not permission to push down.
Flagged system-variable reads (`@@...`), lock functions, `SLEEP()`,
`BENCHMARK()`, and other unsupported side effects therefore remain on MariaDB's
path. Variable-bearing candidates also refuse routines/UDFs. Unsupported source
syntax, including output forms not represented by the dialect, can also make the
variable-aware factory preparse decline eligibility.

`UNCACHEABLE_RAND` remains a separate flag: it is not by itself a blanket
pushdown refusal for statements without user variables. A candidate using
read-only variables must still pass the stricter expression validator. The
whole-unit factory also declines at PREPARE time; variable-bearing statements
in non-conventional statement arenas, including prepared execution, remain in
handler fallback.

#### Read-only user-variable snapshots

`prepare_user_variable_statement()` inspects resolved items in SELECT clauses,
predicates, grouping, ordering and join conditions. `User_variable_items` in
`ha_duckdb_pushdown.cc` combines explicit supported item/function kinds with
MariaDB's virtual-column and expensive-expression walk checks; it does not
assume that `const_item()` alone proves absence of side effects. Unhandled item
shapes, including subqueries and window-function items in variable-bearing
candidates, are refused rather than evaluated speculatively.

`user_variable_value()` in that file reads the fixed get-user-variable items,
not a separate SQL lookup or a raw session-hash value. This retains the native
preparation-time user-variable/binlog handling. In
`prepare_user_variable_statement()`, names are matched with length-aware
`my_strnncoll()` using `thd->user_vars.charset`, so equality follows the server's
user-variable hash collation across SDK versions. Repeated references share
a captured value. Supported values are signed/unsigned 64-bit integers, finite
DOUBLE, exact DECIMAL fitting 38 digits, NULL, binary strings, and validated
UTF-8/ASCII text whose collation matches the connection. Temporal user-variable
values retain MariaDB's stored string representation; canonical temporal
comparisons are validated before admission. Value conversion,
expression shape and coercion checks may still decline the candidate; the
[user-variable compatibility matrix](mariadb-duckdb-incompatibilities.md#user-variables)
records the limits.

The helper calls the explicit-lookup overload of `parse_mariadb_statement()` in
`runtime/mariadb_dialect.cc` once. Its lookup is scoped and thread-local only
during parsing. `finalize_user_variable()` in
`runtime/mariadb_dialect_expression.cc` creates constants with typed scalar
wrappers, so `GROUP BY @n` / `ORDER BY @n` cannot turn into column ordinals when
`@n=1`. VARCHAR and SQLNULL use an intrinsic one-child COALESCE operator wrapper;
VARCHAR keeps string-literal binding behavior needed for temporal comparisons.
No variable content is interpolated into SQL, no SQL-callable resolver function
is installed, and values are not copied into DuckDB's persistent session-variable
namespace. The retained AST owns its values before the resolver scope ends.
`init_scan()` subsequently submits that AST without another parse or lookup.

Lexical preflight is `mariadb_query_has_lexical_mismatch()` (`common/mariadb_lexical_guard.cc` with the THD/charset wrapper in `runtime/duckdb_query.cc`). It uses the actual ANSI_QUOTES/NO_BACKSLASH_ESCAPES flags without compiling per-mode grammars. Refusals include hash/dollar openers, executable/nested or boundary-mismatched comments, unsafe quote boundaries, malformed/NUL SQL source, E-prefixed/charset-introduced literals, and unsupported encoding cases. Double-quoted code tokens require ANSI_QUOTES; eligible quoted UTF-8 source must remain byte-identical under DuckDB normalization. This is not another PEG parse. ASCII scanning is allocation-free; non-ASCII normalization uses an owned string. These source-text checks do not reinterpret bytes inside captured variable values, and do not correct remaining value-semantic differences such as boundary-preserving backslash escapes.

Generated DDL/DML, configuration, appender flushes, internal scans, and `run_in_duckdb()` remain under the base DuckDB dialect. Direct whole-statement UPDATE/DELETE are generated SQL, too: `direct_update_rows_init()` and `direct_delete_rows_init()` (`ha_duckdb.cc`) build it from MariaDB's resolved items, see path 4, and never from the text of the client.

Parameters of a prepared statement are put into the parsed statement as constants by `bind_statement_parameters()` (`runtime/duckdb_query.cc`), for SELECT. In a direct UPDATE or DELETE they are constant items like others. BLOB values, other character sets and `ORDER BY ?` stay in MariaDB.

### Path 1a: Cross-Engine Queries

When a SELECT mixes tables from **different engines** (DuckDB + InnoDB, etc.):

```
ha_duckdb_select_handler::init_scan()
  → registers non-DuckDB tables in a thread-local registry
  → uses the factory-retained AST, or parses under mariadb and restores base
  → submits the AST
    → DuckDB cannot find the table in its catalog
      → replacement scan callback redirects to _mdb_scan('table_name')
        → mdb_scan_function():
           • creates FiberScanState
           • in fiber: new THD, synthetic SELECT * FROM table WHERE …,
             run_synthetic_select()
           • MariaDB result rows → DataChunk via select_to_duckdb interceptor
           • yield() when DataChunk is full, continue() for next chunk
```

The fiber runs on the same OS thread as DuckDB. TLS (`current_thd`, `my_thread_var`) is swapped around fiber spawn/continue calls. The per-table condition is printed by `COND::print()` in `ha_duckdb_select_handler::init_scan()` (`ha_duckdb_pushdown.cc`); `build_synthetic_select()` / `fiber_scan_func()` (`runtime/fiber_scan.cc`) build and execute the synthetic query through MariaDB. This fragment channel is distinct from the top-level DuckDB AST handoff.

**Conditions.** DuckDB keeps every condition of the query and applies it to the
rows of the scan. The WHERE of the synthetic SELECT only saves reading rows that
cannot matter, so it must never drop a row that the query needs.
`external_scan_condition()` (`ha_duckdb_pushdown.cc`) builds it from the WHERE
and the ON clause of the table's own SELECT. It takes only comparisons, LIKE, IN,
BETWEEN and arithmetic over constants and columns of that table; everything else
is left to DuckDB. A WHERE on the inner table of an outer join is used only if it
rejects NULL. A table that the query reads several times is scanned with the OR
of its conditions, or without a WHERE if one of the uses has none. Conditions
outside a derived table or CTE do not reach the tables inside, so such a query
reads the whole table. `FiberScanState::init()` copies the settings that change
how the text is read, such as `sql_mode`, from the session.

**Dates without a day or month.** DuckDB has no `0000-00-00` or `2024-01-00`.
Before a query that reads DATE or DATETIME columns of such a table starts,
`external_tables_have_incomplete_dates()` (`runtime/cross_engine_scan.cc`) looks
for one with the same WHERE; if there is one, MariaDB runs the query. The search
reads the table once more, without converting rows. A date that another session
adds after it is an error.

The server does not know that the background THD works for the session. The
session already holds its own locks on the table and keeps it open, so
`run_synthetic_select()` (`runtime/fiber_scan.cc`) opens it, and the children of a
MERGE table, with `MDL_SHARED_HIGH_PRIO`, `TL_READ_HIGH_PRIORITY` and
`MYSQL_OPEN_IGNORE_FLUSH`: it does not queue behind an ALTER or an UPDATE that
waits for the session, nor wait for the session to close a table that a failed
ALTER marked as old. KILL and
`max_statement_time` reach the background THD through
`DuckdbThdContext::interrupt()`.


A text column of an external table compares by its own collation, as a column of
a DuckDB table does, also a `_bin` or non-UTF-8 one.

**Names.** The registry is keyed by database and table name. DuckDB looks into
its own catalog first, without case and without knowing MariaDB's temporary
tables, so `external_name_conflict()` declines pushdown when DuckDB has another
table with that name, or when two tables of one SELECT go by the same alias. A
temporary table is always read through the session's own handler, because the
background THD cannot open it.

A SELECT that is only a part of the statement, such as one arm of a UNION that
was not pushed down as a whole, is not pushed down.

#### Pushdown modes: `duckdb_cross_engine_ryow`

For an eligible query, the session variable `duckdb_cross_engine_ryow`
(default `OFF`) selects how external (non-DuckDB) tables are read; an active
`LOCK TABLES` / prelocked mode (`thd->locked_tables_mode != LTM_NONE`) also
makes the session read the tables itself, so the fiber's background THD does not
block on locks held by the session. `is_read_by_session()`
(`ha_duckdb_pushdown.cc`) decides this per table: temporary tables, the target
of an `INSERT ... SELECT` in an engine without transactions, and tables of an engine
that the transaction has already written to are always read this way. The server
knows the engine only, so a write to one InnoDB table makes the joins with all of
them read completely until the transaction ends, also after ROLLBACK TO SAVEPOINT. `read_external_tables()` (`runtime/cross_engine_scan.cc`) reads such tables
completely, on the session's own thread and before DuckDB starts, into a
`ColumnDataCollection`, which DuckDB can move to disk. DuckDB may scan a table
from several threads and more often than the query names it, and a handler and its
transaction allow neither.
Eligibility is checked first: when the session reads the tables itself, an external table
containing any invisible column makes the factory decline pushdown.

| Aspect | `duckdb_cross_engine_ryow = OFF` (default) | `duckdb_cross_engine_ryow = ON` |
|---|---|---|
| Scan mechanism | fiber runs a synthetic `SELECT … WHERE …` via `run_synthetic_select()` | `ha_rnd_init` / `ha_rnd_next` on the parent handler, all rows and the used columns before the query starts |
| Transaction | separate background-THD transaction | parent THD's transaction |
| Visibility | committed data only — the fiber runs in a *separate transaction* (background THD), with a snapshot of its own: with REPEATABLE READ it also shows what others have committed since the parent's snapshot. After a write of the parent transaction to the engine its tables are read as with `ON` | **Read-Your-Own-Writes**: the parent's uncommitted writes are visible |
| MariaDB optimizer for the external table | yes — range/index access, ICP (`idx_cond_push`), range-filter pushdown, index choice | no — plain full table scan |
| Conditions | DuckDB applies all of them; the fiber's WHERE drops rows early | DuckDB applies all of them |
| DuckDB `projection_pushdown` | `true` | `true` |

`_mdb_scan` sets `filter_pushdown = false`: with `true` DuckDB would take the
conditions out of the plan and rely on the scan alone, and neither kind of scan
applies DuckDB's `input.filters`. Projection pushdown is on in both modes; the
session reads the columns in the table's read set.

Tradeoffs of `ON`: RYOW at the cost of losing the external engine's range/index
access and `idx_cond_push` for that table (it becomes a full scan). Note that
`cond_push` (engine condition pushdown) is unavailable for InnoDB/Aria/MyISAM/
RocksDB regardless of mode — only ICP is, and only in the `OFF` (fiber) path.

#### Future: conditions and index access in the RYOW path

`read_rows_by_session()` reads the whole table. It runs on the session's thread
with the statement's own `Item` tree at hand, so it could check the conditions
that `external_scan_condition()` finds and use an index range for them. Keep
`filter_pushdown = false`: DuckDB must stay the one that applies all conditions.

### Path 2: DDL via Handler API

```
MariaDB executor calls handler method
  → ha_duckdb::create() / delete_table() / rename_table() / truncate()
    → DDL convertor generates SQL for DuckDB
      (CreateTableConvertor, RenameTableConvertor, etc.)
    → SQL sent to DuckDB Connection
```

ALTER TABLE uses inplace ALTER:
```
check_if_supported_inplace_alter() → HA_ALTER_INPLACE_NO_LOCK
commit_inplace_alter_table()
  → AddColumnConvertor / DropColumnConvertor / ChangeColumnConvertor /
    ChangeColumnDefaultConvertor / ChangeColumnForPrimaryKeyConvertor
  → all generated operations execute in one explicit DuckDB transaction
```

A type changes in place only if every value stays the same (`changes_values()`
in `ha_duckdb.cc`). For all other types, for names that columns swap, and for
AUTO_INCREMENT on another column, the server copies the table, so the values are
those that MariaDB would give, with its errors and `sql_mode`. Other sessions can
read the table meanwhile but not write to it (`HA_NO_ONLINE_ALTER`), and
`LOCK=NONE` gives error 1846. An applier asks for a shared lock instead
(`replace_lock_none()`). With `binlog_alter_two_phase=ON` on the source and several
applier threads such an ALTER can wait for ever, so leave that option off.

Table partitioning is disabled with `HTON_NO_PARTITION`; both
`CREATE TABLE ... PARTITION BY` and `ALTER TABLE ... PARTITION BY` are rejected
before MariaDB creates a partition handler or starts the table-copy protocol.

DROP DATABASE: `duckdb_drop_database()` → `DROP SCHEMA IF EXISTS "db"`.

#### DDL and crash recovery

MariaDB keeps a DDL log of a running statement. After a crash it undoes the
statement, or finishes it if it is already in the binary log. It closes the log
before it commits the statement. Changes that waited in DuckDB for that commit
were lost if the server died in between, and the two catalogs then differed.

DuckDB changes are therefore committed before the DDL log is closed, each group
in one DuckDB transaction, so readers that go around MariaDB's locks see it as
one step:

| Statement | Committed in DuckDB |
|---|---|
| `CREATE TABLE`, `DROP TABLE`, `DROP DATABASE`, `TRUNCATE TABLE` | each table when the server creates, drops or empties it |
| `CREATE TABLE ... SELECT` | the table with its rows, in `extra(HA_EXTRA_END_COPY)` |
| `CREATE OR REPLACE TABLE` | the old table moved aside and the new one created, with its rows for `SELECT`; only the old one moved aside if the new one belongs to another engine |
| `RENAME TABLE`, `ALTER TABLE ... RENAME` | all renames, with the last DuckDB table |
| in-place `ALTER TABLE` | all its changes; a RENAME in the same statement follows |
| `ALTER TABLE`, `CREATE INDEX`, `DROP INDEX` with a table copy | the copy by the server, then the old table moved aside and the new one put in its place |

Recovery has to know how far DuckDB got. Where the catalog alone does not tell,
the same transaction writes a change log: a table `mdb_change_log_<number>` in
the DuckDB schema `main`, with a name longer than a MariaDB table name can be. It
is dropped when the server can no longer undo the statement, or at the next
start. A row is one of:

| old_name | new_name | done | Meaning |
|---|---|---|---|
| a | b | true | renamed; undo renames b back to a |
| a | b | false | an in-place ALTER is committed, its RENAME is still to come; recovery finishes it |
| a | | true | an in-place ALTER is committed; `check_version()` then accepts the new definition |
| a | | false | `DROP DATABASE` left a to the end, because a FOREIGN KEY references it |
| | a | false | a is about to be replaced; undo must not drop it, it is still the old table |
| | a | true | the replacement of a is committed; undo drops it |

A rename that is not in the log did not happen in DuckDB and is not undone. The
exception is a finished table copy (`#sql-alter...`): recovery puts it in the
place of the old table.

If `DROP DATABASE` stops before its last step, a table that waited for its
FOREIGN KEY children is dropped at once if those are gone. Otherwise it stays in
DuckDB, with its row in the change log, until `DROP DATABASE` is repeated or the
server starts again without the children.

Two gaps are left. If a stored function in `CREATE TABLE ... SELECT` writes to
another DuckDB table, all of it is committed at the end of the statement as
before, so that a failure undoes both. And if the server dies after `CREATE
TABLE` has started and before the engine has refused a name that only DuckDB
knows, recovery removes that leftover table.

The server empties a table before it writes `TRUNCATE TABLE` to the binary log.
A crash between the two leaves an empty table and no log entry, as with InnoDB.

#### Table names

DuckDB keeps the case of a name but compares names without it. With
`lower_case_table_names=0` MariaDB can ask for `orders` when DuckDB has `Orders`.
`find_in_catalog()` returns the stored name, and only an exact match is dropped,
in recovery too. Databases that differ only in case share a DuckDB schema, which
keeps the name of the first one. A match belongs to the other database if
MariaDB has a DuckDB table of that name there, and is not exact then. While such
a second database exists, `DROP TABLE` does not touch a table that MariaDB does
not know in the first one: it may be a table of the second that is being renamed.

`CREATE TABLE`, and `ALTER TABLE` with a table copy, refuse a name that DuckDB
already has. So rows left over from a crash of an older version do not come back
in a new table. `DROP TABLE` removes such a table if MariaDB has none of that
name.

#### AUTO_INCREMENT sequences

An AUTO_INCREMENT column takes its ids from a DuckDB sequence named
`mdb_autoinc_<table>` when the table is created. The sequence keeps its name when
the table is renamed, so the engine finds it through the column default. If the
name is taken by a renamed table, a new table gets a number added to it.

A block of ids is taken in a transaction of its own (`reserve_autoinc_block()`),
so that it is in DuckDB's log also if the transaction of the user is rolled back.
Otherwise the ids of deleted rows would be given again after a crash. Only for a
table that is not committed yet the transaction of the user is used.

A row that brings its own id does not move the sequence. `Duckdb_share` therefore
remembers the highest id that INSERT or UPDATE gave a row
(`Duckdb_share::note_given_id()`) and drops cached ids up to it, and
`ha_duckdb::move_sequence()` moves the sequence with `setval()`, once per
statement. `reserve_autoinc_block()` compares each new block with that id and with
`max(id)` of the table, which covers rows from older versions. Rows that DuckDB
itself writes with explicit ids are noticed only when the cached block
(`duckdb_autoinc_cache_size`) is used up or the table is reopened. `ALTER TABLE ...
AUTO_INCREMENT=N` and `TRUNCATE` set the sequence too. An `ALTER TABLE` that
copies the table gives the copy a sequence of its own, which goes on where the
old one stood (`ha_duckdb::next_id()`). A sequence ends at
9223372036854775807; ids above it, in a BIGINT UNSIGNED column, follow `max(id)`.

DuckDB 2.0.1 keeps a pointer to the last value of a sequence in the undo buffer
of the transaction, also after that block was written to disk for lack of memory.
A later `nextval()` of the same transaction then wrote into other data, and
`COMMIT` could crash the server. `runtime/duckdb_sequence_usage.cc` replaces
`DuckTransaction::PushSequenceUsage()` and keeps the block in memory until the
transaction ends. Remove it with a DuckDB that has
[29763](https://github.com/duckdb/duckdb/pull/29763).

### Path 3: Row-by-Row DML

```
ha_duckdb::write_row() / update_row() / delete_row()
  → duckdb_register_trx(thd)
  → if BatchState == NOT_IN_BATCH:
      InsertConvertor / UpdateConvertor / DeleteConvertor
        → generates SQL: INSERT INTO … VALUES (…) / UPDATE … / DELETE …
        → duckdb_query(connection, sql)
  → if BatchState == IN_INSERT_ONLY_BATCH or IN_MIX_BATCH:
      DeltaAppender::append_row_insert/update/delete()
        → DuckDB Appender API → temp table → flushed at commit
```

`UpdateConvertor` / `DeleteConvertor` identify the row by the primary key
(`DMLConvertor::fill_index_fields_for_where()` in `convertor/dml_convertor.cc`).
If DuckDB does not enforce a primary key (the table has none, or it was created
with `duckdb_ignore_pk=ON`), the row that MariaDB read is found by its DuckDB row
id instead (`ha_duckdb::ambiguous_row_id()`), so one of two equal rows can be
changed. A column named `rowid` hides the row id: such a table without an enforced
key refuses a row-by-row UPDATE, and DELETE finds its rows by the values of all
columns, so LIMIT can delete more than one of equal rows. The scan holds the vacuum lock of DuckDB until the transaction ends, or a
checkpoint could give the rows other ids. It waits while a full checkpoint runs,
as INSERT and DELETE in DuckDB do. Row events of a table without a declared key read
their row and change it by its row id, too. With a declared key that DuckDB does not
enforce they find rows by that key, and change duplicates together. Keep
`duckdb_require_primary_key=ON` (the default) for tables written by row events.

An UPDATE or DELETE reads only rows that can satisfy its condition:
`ha_duckdb::find_matching_rows()` lets DuckDB check the parts of the condition
that `build_duckdb_condition()` can translate, and MariaDB checks the whole
condition on the rows that are left.

INSERT IGNORE, REPLACE, `INSERT ... ON DUPLICATE KEY UPDATE`, `LOAD DATA` with
IGNORE or REPLACE and UPDATE IGNORE must hear about a taken key before DuckDB does,
because a violated constraint would end the DuckDB transaction. The server announces
them with `HA_EXTRA_IGNORE_DUP_KEY`, and `find_duplicate()` looks for a row with the
same unique key before each insert. This costs about a millisecond per row, and more
for a unique key that is not the primary key: DuckDB has no index for it. Once these
queries have taken as long as reading all keys of the table would, `fill_key_filter()`
puts the keys into a Bloom filter, about 10 MB for a million rows and at most 50
million keys, which `duckdb_memory_limit` does not include. A row whose keys are not in it goes to the batch
without a query, so a load of new rows is about as fast as a plain INSERT; each row
that does meet a taken key is still written on its own.

Another transaction can insert the same key at the same time. `KeyLocks`
(`runtime/duckdb_key_locks.h`) remembers the keys that open transactions have
inserted. A statement of the kind above waits for them, up to
`duckdb_lock_wait_timeout` seconds, and then reads with a new snapshot. It does so
only for its first row and as the first statement of a transaction, so that two
transactions never wait for each other. If a key is taken all the same, the error is
1213 and not 1062, for the statement would succeed the next time.

A plain INSERT in a stored program or trigger looks for its primary key first, too:
from the batch the error would come too late for a handler.

A key that a transaction inserts itself for the second time is found without DuckDB,
by a table of 64-bit hash values (`InsertedKeys`, up to a million keys).

The rows of a batch are written set by set: first the old keys of the statement
go, then its new rows come. Rows of row events are valid one after another
instead, so there the last image of a key wins (`DeltaAppender::m_in_order`).
An UPDATE that gives a row the key of a row it changes only later is refused:
its row events could not be applied one by one. InnoDB refuses it too, but goes
in key order, while DuckDB goes in the order in which the rows were written.

INSERTs of one transaction share a batch. If one fails, its rows are taken out
of the batch again. DuckDB has no savepoints: if a failed statement has already
changed DuckDB (a batch of more than 204800 rows, `duckdb_dml_in_batch=OFF`, a
duplicate key, a DuckDB table read row by row while the statement writes), the
whole DuckDB transaction is undone. Without earlier changes only its snapshot is
lost then, with a warning. If it had earlier changes, it is marked
invalid: later statements and COMMIT return an error
(`DuckdbThdContext::undo_statement()`).

### SAVEPOINT

DuckDB has no savepoints, so `Savepoints` (`runtime/duckdb_savepoints.cc`) keeps
what is needed to undo later changes. Before a statement after a SAVEPOINT writes,
the old versions of the rows that it changes and the primary keys that it adds go
into two temporary tables of the same DuckDB transaction, with the number of the
last savepoint. ROLLBACK TO takes the oldest entry of each key since the savepoint:
it deletes the rows that were not there, sets the changed ones back and adds the
deleted ones again, in the order that FOREIGN KEYs need. If DuckDB joined the
transaction only after the savepoint, all of its part is rolled back, and its row
locks go, as in InnoDB. RELEASE only forgets the number. A table without a primary key in
DuckDB is copied as a whole before each statement that changes it, and refused with
more than a million rows.

Every statement after a SAVEPOINT has one of its own, so a statement that fails is
undone alone, with what its triggers and functions have written. For the same reason
it writes its batch before it ends, looks for taken keys first, as INSERT IGNORE does,
and changes keys row by row in their order: DuckDB's own error for a duplicate key
would end the transaction. A FOREIGN KEY error, a write conflict and an error at the limits of a
type still do, and then ROLLBACK TO returns an error. A statement that writes one row
takes about a millisecond more; transactions without a SAVEPOINT do not pay for it.

### Path 3a: Row-Based Replication Apply

A replica applies `Update_rows`/`Delete_rows` events through the same
`update_row()` / `delete_row()` entry points, without reading the row first:

```
Rows_log_event::find_row()                    (sql/log_event_server.cc)
  → unpacks the before-image into record[0]
  → ha_duckdb::rnd_pos_by_record()           // HA_PRIMARY_KEY_REQUIRED_FOR_POSITION
      → returns success without a lookup (only for the replication applier)
Update_rows_log_event::do_exec_row()
  → unpacks the after-image into record[0]
  → ha_duckdb::update_row()
      → rejects the event unless write_set covers all columns
      → batch: DeltaAppender::append_row_update()   (delete marker + full row)
        otherwise: UPDATE … WHERE <before-image PK>
```

For a table without a primary key the server looks for the row itself: it scans
the table and compares all columns. `ha_duckdb::find_row_of_event()` lets DuckDB
find the candidates first, by the columns of simple types. The row is then
changed by its DuckDB row id, so one event changes one of several equal rows.
Such events are not batched.

Requirements and limitations:

- **The master must log full row images (`binlog_row_image=FULL`, the
  default).** The batch path stores the whole `record[0]` as the new row
  version, so columns absent from a `MINIMAL`, `NOBLOB` or `FULL_NODUP`
  after-image would be replaced by defaults. `ha_duckdb::update_row()` checks
  `write_set`, which `Rows_log_event::do_apply_event()` narrows to the
  after-image columns, and fails the event with an error naming
  `binlog_row_image=FULL` instead. The requirement applies to the master
  table regardless of its engine (InnoDB master → DuckDB replica included).
  The same check fires when the replica table has more columns than the
  master table.
- **Missing or conflicting rows are not detected.** Because no lookup is done,
  a DELETE of a row absent on the replica is a silent no-op; an UPDATE of such
  a row is a no-op without batching and inserts the after-image with batching
  (the flush deletes by key, then inserts). An UPDATE that changes the primary
  key to an existing key replaces that row with batching. Without batching,
  a DuckDB primary key constraint rejects the conflict; tables created with
  `duckdb_ignore_pk=ON` or before primary key generation (unless a FOREIGN KEY
  child added one) can retain duplicates.
  `slave_exec_mode=STRICT` is therefore not enforced for DuckDB tables.
- **Several applier threads** can start a transaction before the one before it has
  committed, in every mode, and rely on the engine to notice if it needs those rows.
  DuckDB would not notice, see above. So a thread claims the unique keys of each row
  before it changes the row (`ParallelApply`, `ha_duckdb::claim_applied_row()`). It
  waits for an earlier transaction that has the same key, and then takes a new
  snapshot, or the server repeats it if it has changed rows already. A later
  transaction that has the key is rolled back and repeated. A change without known
  keys waits until DuckDB has all earlier transactions: a statement event, an UPDATE or
  DELETE in a table without a primary key, a table with a FOREIGN KEY or with a unique
  key on a prefix. So does every transaction if `mysql.gtid_slave_pos` is an Aria or
  MyISAM table, for the server cannot repeat a COMMIT then. A statement event also has
  all later transactions with claims repeated, and waits until they are rolled back.
- **Crash-safe with GTID positions.** The position in `mysql.gtid_slave_pos` and
  the DuckDB data are one transaction, see
  [Two-phase commit and crash recovery](#two-phase-commit-and-crash-recovery).
  The position in `relay-log.info` (`MASTER_USE_GTID=no`) is not part of it.

### Path 4: Direct UPDATE/DELETE (Statement Pushdown)

```
ha_duckdb::cond_push(), info_push()              // remember condition and values
ha_duckdb::direct_update_rows_init() / direct_delete_rows_init()
  → build_duckdb_condition(), build_duckdb_assignments()
                                                 (runtime/duckdb_direct_dml.cc)
  → what they cannot translate: prepare_dml_query()  (ha_duckdb_pushdown.cc)
  → UPDATE, or with such a query: count the matching rows
ha_duckdb::direct_update_rows() / direct_delete_rows()
  → run one statement in DuckDB, return its row count
```

The server offers this path for a single-table statement that is not logged row
by row. At first it is built from MariaDB's items, from parts that give the same
result in both:

- **Condition:** a column compared with a constant (`=`, `<=>`, `<>`, `<`, `>`,
  `IN`, `BETWEEN`, `LIKE`, `IS NULL`), or two of the calculations below
  (`price * qty > 100`, `YEAR(day) = 2020`), with AND and OR. Text is compared by MariaDB's
  own collation code, through the functions `__mariadb_text_compare()` and
  `__mariadb_text_like()`. A DATE or DATETIME is compared with the full time of
  the constant.
- **Values:** constants that MariaDB has converted to the type of the column
  without a warning, and calculations with integers and decimals (`NumberBuilder`):
  `+ - *`, division by a constant, `ROUND()`, `FLOOR()`, `CEIL()`, `MOD()` by a
  constant, `IF()`, `CASE WHEN`, `IFNULL()`, `COALESCE()`, `GREATEST()`, `LEAST()` and
  the parts of a DATE or DATETIME (`price * 1.05`, not `price * 1.05e0`). No step may
  need more than 38 digits, and each is rounded where MariaDB rounds. If one row would
  be out of range, the statement runs row by row and gives MariaDB's error. MariaDB's
  note 1265 about cut digits is not given.
- `ON UPDATE CURRENT_TIMESTAMP` is added. Only rows that change are updated and
  counted.

If a part has no such translation, the text of the statement is parsed with the
dialect, and `rows_to_change()` (`runtime/mariadb_statement.cc`) makes the SELECT of
the new values out of it, with the same WHERE. It has to pass all checks of a
pushed-down SELECT: `ReadAsSelect` shows them the new values as the select list and
the condition as WHERE. `ChangeOfRows` then makes the statements from this one syntax
tree. All of them run with the plan rules of MariaDB, others of the engine do not
(`AsWritten`).

The first statement of a transaction, so each one with autocommit, runs in one pass
(`change_in_one_pass()`), whether its parts were translated or parsed: an UPDATE of all
matching rows. The function `mariadb_store()`, or `mariadb_change()` if there are
several new values and the condition does not name the whole primary key, around the first one counts the
rows that change and notes a value that would be stored in another way or not at all
(`ask_for_value()`): too long, out of range, no label of the ENUM, a time that the
clocks skip, NULL. If there is one, or an error, the transaction starts again and
MariaDB updates row by row, with its error or warning. DuckDB could not undo the
statement alone later in a transaction, and a FOREIGN KEY could refuse the rows that do
not change. An UPDATE of one row by its whole primary key still needs only one statement
then (`change_one_row()`): `mariadb_store()`, or for several values `mariadb_takes()` in its
WHERE, counts the row and leaves it as it is if a value does not fit. If the
transaction has changes and an integer calculation could overflow, MariaDB reads the
rows, because an error in DuckDB would end the transaction. Others, and those with a CHECK, take several steps:

1. a query that counts the matching and changed rows and the values that do not fit;
2. for a CHECK, a query of the rows that violate it with the new values;
3. the UPDATE or DELETE, for up to 1000 rows by their row ids.

A warning that MariaDB would give while it calculates is an error in a strict
`sql_mode`. `WarningNotes` (`runtime/mariadb_checks.cc`) puts functions around
divisors, sums of dates, logarithms and JSON documents that note it, but not where
MariaDB does not calculate them: `b` in `IF(a, b, c)`, or what follows a false
condition with AND. Then, too, MariaDB reads the rows.

Row by row (path 3) go: what a SELECT cannot do in DuckDB either, primary key and
AUTO_INCREMENT columns, a value that reads a column assigned before it (unless it is a
calculation with constants), generated columns and CHECKs on a changed column that are
no simple comparison, views, `RAND()`, `UUID()`, user variables next to functions,
casts that can lose something, comparisons of `FLOAT(M,D)`, tables of other engines in
a subquery, `IN` lists with more than 100,000 numbers or 1000 other values, ORDER BY
with LIMIT, LIMIT and IGNORE. For these, and if the changes are logged row by row or
the table has a trigger, `query_matching_rows()` uses the same query to read only the
rows that match. A row that already violates a CHECK (written with
`check_constraint_checks=0`) is not refused when the statement changes other columns
only.

### Path 5: Table Scan Fallback (rnd_*)

When MariaDB reads a DuckDB table through the row interface, `ha_duckdb.cc`
uses a native storage cursor rather than issuing a materialized `SELECT *`:

```text
rnd_init()
  → end any previous scan; register the THD's DuckDB transaction
  → flush pending appenders into that transaction
  → resolve the table and retain its DataTable storage
  → create per-handler NativeScan / TableScanState
  → DataTable::InitializeScan() over mapped non-system-invisible columns
rnd_next()
  → check the THD kill state
  → reset the exhausted DataChunk; DataTable::Scan() fetches the next chunk
  → convert one row to MariaDB Field values; return EOF for an empty chunk
rnd_end() / close()
  → release the current chunk, cursor and storage reference
```

`rnd_init()` and `rnd_next()` call the storage APIs under
`ClientContext::RunFunctionInTransaction()` in `ha_duckdb.cc`. Transaction
registration before initialization keeps the cursor in the THD transaction;
flushing an appender does not commit it. Scans include transaction-local data,
so the connection can read its own uncommitted writes. Reinitialization, scan
errors and the explicit kill check also release scan state through `rnd_end()`.
EOF cleanup is completed by the framework's end-of-scan call, not by retaining
an entire result until then.

Each open handler has an independent cursor, but uses the same per-THD
connection/transaction. Unlike a `Connection::Submit()` SQL result stream, this
cursor does not occupy `ClientContext::active_query`. MariaDB can interleave
several handler cursors in a join and invoke writes on that connection without
cancelling an open SQL result stream. A separate read connection would not
preserve the parent's uncommitted-data visibility.

The handler retains the current chunk and storage scan state, not a result
collection proportional to the full table. Chunk row capacity is not a byte
budget: variable-width payloads, pinned storage blocks and the number of open
cursors still consume memory. DuckDB's shared buffer pool, MariaDB join/sort
buffers and write buffers are additional consumers. This removes the known
full-result materialization source of OOM, not every possible OOM. The path
still scans and converts all mapped columns; MariaDB evaluates the remaining
query logic. It does not add handler index access or analytical filter pushdown,
and a fallback plan can still request an unsupported row-interface operation.

#### Scans and checkpoints

A checkpoint takes the database checkpoint lock and then, table by table, the
table lock. An UPDATE, a DDL and a `nextval()` share the database lock until
their transaction ends. An open scan must therefore not hold a table lock: a
statement that scans first and writes later would wait for the checkpoint while
the checkpoint waits for the scan, and `KILL` does not reach either of them.

DuckDB does not change the data under a scan: a checkpoint builds a new row
group tree and puts it in place of the old one, and a scan keeps the tree it
started with. But that tree protects only the parts that are already loaded.
Delete marks and column metadata that are still on disk are read through plain
pointers, and later checkpoints overwrite those places.

So `open_native_scan()` in `ha_duckdb.cc` holds the table lock only while it
opens the scan, and loads both for every row group before it lets the lock go.
It waits for nothing else meanwhile, so it can delay a checkpoint but not
deadlock with it. The first scan of a big table after a restart starts a little
later because of this, also with LIMIT; a handler does not repeat it until a
checkpoint has replaced the tree. DuckDB's own table scans, used by pushed-down queries, take no
table lock at all (since v1.5, duckdb/duckdb#19867) and do not load the metadata
in advance.

After an UPDATE, a DDL or a `nextval()` commits, DuckDB keeps its share of the
database lock until every older transaction has ended. A long SELECT therefore
still holds checkpoints back once something was updated during it.

#### Key lookups

The server reads a table with a constant key, and some joins, through
`index_read_map()` even though `index_flags()` offers no index. The engine
answers only equality on the leading columns of a key, as a scan: integer key
columns become DuckDB filters, so whole row groups are skipped, and
`key_cmp_if_same()` checks every row that is left. A lookup by a string key reads
the whole table. Other index calls still return `HA_ERR_WRONG_COMMAND`.

#### Row positions

A sort with a TEXT column, a join in UPDATE or DELETE and similar plans read a row
again through `rnd_pos()`. A checkpoint can move rows, so the engine does not use
the DuckDB row id as an address: `position()` keeps the row in a
`ColumnDataCollection`, which DuckDB can move to disk, and `reset()` frees them at
the end of the statement. UPDATE and DELETE with ORDER BY or LIMIT run this way in
MariaDB, because DuckDB has no such syntax. In a table without a primary key they
find their rows by row id, see path 3.

#### Fallback warning

The factories record a refusal reason through
`DuckdbThdContext::record_select_pushdown_rejection()`; only a successful actual
`ha_duckdb::rnd_init()` calls `warn_select_fallback()`
(`runtime/duckdb_context.cc`). SELECT and INSERT ... SELECT fallback therefore
emit at most one such warning per THD query ID, not per table, inner-loop rescan,
or rejected factory attempt:

```text
Warning 1105 DuckDB: falling back to MariaDB row-by-row execution (user variables or side effects)
```

Read it with `SHOW WARNINGS` immediately after the statement. Reasons are
fixed diagnostic text, not variable values, and can be generic when no specific
refusal was recorded. There is no new warning-mode sysvar. The diagnostic alone
must not fail strict INSERT ... SELECT: `warn_select_fallback()` uses a scoped
`Abort_on_warning_instant_set`, leaving normal conversion/error handling intact.
Other DML/DDL row scans do not produce this SELECT/source-fallback diagnostic.
Queries such as EXPLAIN, LIMIT 0, or plans optimized away need not open a cursor,
so absence of this warning is not by itself universal evidence of pushdown.

---

## Verification Snapshot: Native Scans and User Variables

Local verification on 2026-12-19 used MariaDB 13.2.2 with Debug plugin/DuckDB
builds at DuckDB pin `8d78114e90a5` (v2.0.1):

- The repeated full MTR run passed all 80 enabled runs with two workers and
  `--check-testcases`; three server-debug-only tests were skipped and existing
  disabled tests stayed excluded. No internal testcase-check failures were found.
- Subsequent coercion/temporal edge guards passed the standalone
  `mariadb_dialect_test` and a fresh targeted MTR run of `user_variables` and
  `unix_timestamp_time_zone` against the rebuilt plugin.
- `user_variables.test` covers numeric limits, exact decimal admission, NULL,
  byte-safe text/BLOB values, quoted/dotted names, repeated references, grouping,
  ordering, UNION, INSERT ... SELECT into InnoDB, prepared-execution fallback,
  assignments, routines/native side effects and rejected coercions/collations.
- `streaming_select.test` covers native handler joins, transaction-local reads,
  writes while scanning, early LIMIT, timeout and recovery, warning deduplication
  and strict INSERT ... SELECT. Its 210,000-row payload scan reads 215,040,000
  bytes, but asserts results rather than a peak-RSS or hard-memory threshold.
  The explicit `SLEEP(0)` conditions keep these probes in handler execution now
  that a read-only `@floor` alone can be pushed down.

An earlier four-worker full run failed the `< 5 seconds` `now_ok` comparison
in `unix_timestamp_time_zone`; isolated reruns and the full repeated run passed
without changing its expectation. The cause was a real defect, fixed since:
`UNIX_TIMESTAMP()` returned the time the server started. The documented
transaction-start versus statement-start difference remains.

The cross-engine variable-predicate probe described above was run separately
while updating documentation and exposed an untested wrong-result case. The
80 passing runs are therefore regression evidence, not complete cross-engine
variable coverage, a security/release gate, or proof that every large fallback
query is safe from OOM.

## Transaction Coordination

```
MariaDB THD
  │
  ├─ external_lock(F_WRLCK/F_RDLCK) / start_stmt()
  │    └─ duckdb_register_trx()
  │         ├─ trans_register_ha(stmt)   // register with MariaDB TC
  │         ├─ trans_register_ha(all)    // if explicit transaction
  │         └─ DuckdbThdContext::duckdb_trans_begin()  // BEGIN in DuckDB
  │
  ├─ rnd_init()
  │    └─ duckdb_register_trx() → flush_appenders() → native storage cursor
  │
  ├─ write_row / update_row / …
  │
  ├─ duckdb_prepare()                   // binary log or another engine too
  │    ├─ duckdb_transaction_invalid()  // fail 2PC if DuckDB aborted
  │    ├─ flush_appenders()
  │    └─ commit_in_prepare()           // COMMIT in DuckDB, see below
  │
  ├─ duckdb_prepare_ordered() / duckdb_commit_ordered()
  │                                     // the order of the binary log
  ├─ duckdb_commit()
  │    ├─ end_prepared_commit()         // after commit_in_prepare(), or else:
  │    ├─ duckdb_transaction_invalid()
  │    ├─ flush_appenders()
  │    └─ DuckdbThdContext::duckdb_trans_commit()
  │
  └─ duckdb_rollback()
       └─ DuckdbThdContext::duckdb_trans_rollback()
```

XA transactions are rejected (`reject_xa_if_active`). See
[SAVEPOINT](#savepoint).

#### Two-phase commit and crash recovery

DuckDB finds conflicts only in its COMMIT and cannot prepare a transaction. So it
commits in `prepare()`, before the binary log and the other engines: a conflict
then rolls back everything. After a crash DuckDB can have transactions that the
binary log lacks, and they are undone at the next start
(`runtime/duckdb_commit_order.cc`):

- `CommitOrder` gives each such transaction a ticket. The binary log gets them in
  the same order, so what it lacks is always at the end of DuckDB's log. MariaDB
  writes a very large transaction past the queue of the binary log, so one of more
  than 1 MB waits until all earlier ones are decided.
- DuckDB would sync its log in each COMMIT and let nobody else commit meanwhile.
  `LogSync` takes the sync out of the COMMIT, and one sync serves all transactions
  that have written by then. No transaction goes on to the binary log before its
  changes are on the disk. If the sync fails, the server stops, as InnoDB does it.
- Other sessions see the changes before the binary log has them. A transaction that
  can have seen another one waits until that one is decided, so that the binary log
  does not put both into one group, whose transactions are applied in parallel.
  It also waits for one that it has not seen but needed: DuckDB compares keys with
  what is committed by now (`KeyUse`). Of two transactions of parallel appliers the
  changed keys are known (`AppliedRows`), so only those that share one wait.
- Parallel appliers commit in the order of the source. Each one waits until DuckDB has
  committed the one before it, and not for the binary log, so they share its syncs.
- The transaction writes its ticket and MariaDB's transaction number to the
  sequence `main.mdb_commit_order`, which puts them into DuckDB's log.
- `<database>.commits` says up to which ticket everything is decided, at most a
  second late. Any other
  COMMIT in DuckDB (DDL, `run_in_duckdb()`, staged apply) waits for the undecided
  transactions before it, for it must not be undone with them. So does a
  checkpoint. DuckDB's own automatic checkpoints are therefore off, and
  `AutomaticCheckpoints` runs them in a thread.
- At start `CommitRecovery` reads DuckDB's log before the database is opened. The
  server asks for the undecided transactions as for prepared ones of InnoDB
  (`recover()`, `commit_by_xid()`, `rollback_by_xid()`). Then the log is cut before
  the first transaction that was rolled back, and the database is opened. That
  happens after the plugins are initialized.
- The binary log does not have every transaction: it can be off, also for a session,
  and a target without `log_slave_updates` does not log what it applies. For these
  the other engines decide. DuckDB is the last to prepare and to commit
  (`move_to_end()`). So if InnoDB does not list such a transaction as prepared, it
  has committed it, and DuckDB keeps it. This needs
  `innodb_flush_log_at_trx_commit=1` if the machine can fail and not only the server.

If the binary log cannot be written after the COMMIT in DuckDB,
`duckdb_commit_error_action` decides. `WARNING` (default) keeps it in DuckDB only.
Warning 1196 and a line in the error log name the tables, which need to be loaded
again. `ABORT_SERVER` stops the server, and the next start undoes the transaction in
DuckDB. A full disk is not such an
error at first, for MariaDB waits for free space; killing the session that waits
is. Errors of the binary log cache are found before the COMMIT.

Other sessions can see the changes in DuckDB a moment before those in InnoDB. DDL,
the staged apply, Galera and a binary log inside InnoDB (`--binlog-storage-engine`)
do not commit in `prepare()`. With the last two a crash can leave the engines
different.

`START TRANSACTION WITH CONSISTENT SNAPSHOT` shows the same moment in DuckDB, in
InnoDB and in the binary log, also for `mariadb-dump --single-transaction
--master-data`. The server holds `LOCK_commit_ordered` meanwhile. If DuckDB is ahead
then, `duckdb_start_consistent_snapshot()` releases the lock, waits for those
transactions, and starts the snapshots of the other engines again. There are two
exceptions. With Galera or a binary log inside InnoDB the statement gives a warning.
And if a transaction reads or writes an Aria table, MariaDB commits it without
`prepare()`, first in the binary log and then in one engine after the other: a
snapshot between them can lack its part in DuckDB, and so can DuckDB after a crash.

#### Write conflicts

DuckDB compares two UPDATEs of the same column and two DELETEs of the same row,
but not an UPDATE with a DELETE, nor UPDATEs of different columns. A change of
another session could vanish that way. `runtime/duckdb_write_conflicts.cc` wraps
`DataTable::Update()` and `DataTable::Delete()` at link time and fails with a
conflict if another transaction has changed one of the rows and the transaction
does not see it. That holds for every SQL that reaches DuckDB, batched rows
included. A direct UPDATE or DELETE that is the whole transaction waits for the
other transaction, up to `duckdb_lock_wait_timeout` seconds, and starts again
(`repeat_after_conflicts()`). All other statements return the error, and the
application repeats the transaction. That includes every UPDATE and DELETE while
the binary log has row events, for MariaDB passes the rows one by one then. After
a DuckDB bump check the two mangled names in `runtime/CMakeLists.txt`.

Another session can also change the table itself after a transaction has begun.
The server then uses the new definition, but the snapshot of the transaction
still has the old table. `register_table()` therefore asks `changed_by_others()`
(`runtime/duckdb_table_changes.cc`) before each statement of an older
transaction: a table that it writes to must not have changed at all. One that it
reads must have the same columns, and the server must not have put another table
under its name, or altered it, as
`RENAME`, `CREATE` and `ALTER` do (`note_replaced_table()`). Otherwise the statement gets error 1213. Online
compaction replaces tables too, but with the same rows, so it does not disturb a
long read. After `TRUNCATE` a transaction still reads the rows of its snapshot.

What a transaction only reads is not compared. An `INSERT ... SELECT` can copy
rows as they were before another session changed them, where InnoDB locks the
rows that it reads. `SELECT ... FOR UPDATE` and `LOCK IN SHARE MODE` are refused
(inside another statement, such as `INSERT ... SELECT`, they lock nothing), and all isolation levels, also `SERIALIZABLE`, read one snapshot without locks.

---

## Batch DML (DeltaAppender)

For bulk INSERT, the insert-only path appends directly to the target table. For mixed
INSERT/UPDATE/DELETE within a transaction:

1. Creates a **temporary table** cloning the target schema + 3 auxiliary columns (`#mdb_delete_flag`, `#mdb_row_no`, `#mdb_trx_no`).
2. Writes inserted row versions and delete markers via the `duckdb::Appender` API.
3. On `flush()` (at commit/prepare), deletes target rows for every primary key present in the temporary table.
4. For each primary key, selects the temporary row with the greatest `#mdb_row_no` and inserts it unless that latest row is a delete marker.
5. The temp table lives in the connection-local temporary catalog — invisible to other sessions.

## FOREIGN KEY constraints

DuckDB enforces FOREIGN KEYs; ha_duckdb only passes them on.

- **Parent key.** Creating a child runs `ALTER TABLE parent ADD PRIMARY KEY`
  when the parent has no key on the referenced columns, and warns. The
  parent then rejects duplicates and NULLs there, for every `INSERT` and
  load. The key stays when the child is dropped. It needs the `ALTER`
  privilege on the parent, which is locked until the transaction ends.
- **Refused** (`ER_ALTER_OPERATION_NOT_SUPPORTED`): actions other than
  RESTRICT / NO ACTION, MATCH FULL / PARTIAL, self-references, parents in
  another database or not in DuckDB, parents whose `PRIMARY KEY` uses a
  case- or accent-insensitive collation index, `ADD FOREIGN KEY`, engine
  switch of a child or parent, renaming either, and a multi-table
  `DROP TABLE` that drops a parent before its child or without it.
- **ALTER.** DuckDB cannot change, drop or rename a referenced table, nor a
  FOREIGN KEY. So a parent only gets new columns and defaults in place, and a
  child does not change the columns of its keys. For all else the server copies
  the table, and `replace_table()` (`runtime/duckdb_foreign_key_tables.cc`) puts
  the copy in its place: it creates all tables that depend on it again, with
  their rows, in one DuckDB transaction. `lock_changed_tables()` waits before it
  for transactions that write to those tables or to their parents. The copy
  carries the keys in its comment, so that recovery can finish the statement.
- **Two sessions.** DuckDB looks for a parent or a child in the index of the
  other table. It does not notice that another transaction has deleted the
  parent, nor a child that is not committed yet. `runtime/duckdb_foreign_key_claims.cc`
  therefore wraps the functions that append rows. A transaction claims the
  parent rows that its new rows refer to, until it ends, and then checks that
  nobody has deleted them. A `DELETE` deletes first and looks for claims
  afterwards, so of two transactions at the same time at least one sees the
  other and gets error 1213. A claim ends after the commit, when the child is in
  the index. A direct `UPDATE` or `DELETE` that is the whole transaction waits
  instead, see [Write conflicts](#write-conflicts). Look up the state of a
  connection before `claims_mutex` is locked: a new `ParentClaims` locks it while
  DuckDB's registry of states is locked. DuckDB compiles `src/storage` as one
  unit, so only calls from outside it can be wrapped: after a DuckDB bump check
  the mangled names in `runtime/CMakeLists.txt` and who calls `LocalAppend()`.
- **Parallel DDL.** DuckDB changes the entry of the parent when a child is
  created, altered or dropped, and two such changes at once are a conflict. So
  each takes a metadata lock on the parents before its DuckDB transaction
  begins (`lock_parents()`, `lock_own_parents()`). Do not look up an index in
  `duckdb_indexes()`: it lists the whole catalog and fails while another session
  renames any table with an index. Use `myduck::key_index()`.
- **Limitation.** `foreign_key_checks=0` has no effect: DuckDB always checks. Load
  parents before their children. `INSERT IGNORE` of a child without a parent
  fails with error 1452 and does not skip the row.
- **Limitation.** Deleting a child row and then its parent row in one
  transaction fails; commit between the two deletes.
- **Batching.** Tables in an FK are never batched, so a violation is
  reported by its own statement. The staged DT apply refuses such a table,
  child or parent, with native decode on or off: the worker would commit the
  row apart from the position, and the merge deletes a changed row before it
  inserts it again, which a referenced parent does not allow. The apply that
  commits rows and position together accepts it
  (`duckdb_cdc_apply_pipeline=OFF` and `duckdb_cdc_inject_workers=1`).
- **Metadata.** `SHOW CREATE TABLE`, `information_schema` and `mysqldump`
  do not show FKs; `duckdb_constraints()` does.

---

## SQL Translation Layer

### DDL Convertors (`convertor/ddl_convertor.cc`)
Translate MariaDB DDL → DuckDB DDL:
- Data type mapping (MariaDB types → DuckDB types)
- Expression defaults (read from `TABLE_SHARE::vcol_defs` binary blob, since the Item tree is invalid at `ha_duckdb::create()` time)
- PRIMARY KEY → a DuckDB PRIMARY KEY constraint by default; `duckdb_ignore_pk=ON` omits it while retaining column NOT NULL declarations (unless a FOREIGN KEY child adds one, see [FOREIGN KEY constraints](#foreign-key-constraints)). This affects newly created or rebuilt tables, not existing storage. Primary key changes use ALGORITHM=COPY. DuckDB compares PRIMARY KEY values by bytes, so a key with text that is not of a `_bin` collation gets a unique index over MariaDB's sort keys instead (`pk_index_exprs()` in `convertor/ddl_convertor.cc`). DuckDB refuses most ALTER TABLE operations while an index depends on the table, so `ha_duckdb::rename_table()` and `ha_duckdb::commit_inplace_alter_table()` (`ha_duckdb.cc`) drop the index and create it again in the same DuckDB transaction. DuckDB indexes address columns by position, so it cannot drop a column that stands before an indexed one; `ha_duckdb::check_if_supported_inplace_alter()` sends such a DROP COLUMN to ALGORITHM=COPY, judging by the MariaDB primary key alone.
- ADD/DROP/CHANGE COLUMN, RENAME TABLE

### DML Convertors (`convertor/dml_convertor.cc`)
Generate INSERT/UPDATE/DELETE SQL from MariaDB row buffers.

### MySQL Compat Functions (`runtime/duckdb_mysql_compat.cc`)
~1000 lines of C++ scalar UDFs registered in DuckDB for MariaDB SQL compatibility: `mid`, `oct`, `bin`, `hex`, `locate`, `addtime`, `subtime`, `regexp_replace`, `field`, `elt`, etc.

### DuckDB Value → MariaDB Field (`convertor/duckdb_select.cc`)
`store_duckdb_field_in_mysql_format()` converts DuckDB `Value` objects to MariaDB `Field::store()` calls when reading query results.

---

## Source Code Map

The map uses the server-tree `storage/duckdb/` prefix; in the out-of-tree checkout these files are at the repository root.

```
storage/duckdb/
├── ha_duckdb.h/cc                — handler class, handlerton, DDL/DML entry points
├── ha_duckdb_pushdown.h/cc       — SELECT/unit eligibility, source extraction, AST streaming
├── duckdb_udf.cc                 — UDF plugin registration
├── duckdb_plugin_api.h/cc        — C API for the DT plugin (plugin API 10)
│
├── convertor/
│   ├── ddl_convertor.h/cc        — CREATE/ALTER/DROP/RENAME SQL generation
│   ├── dml_convertor.h/cc        — INSERT/UPDATE/DELETE SQL generation
│   └── duckdb_select.h/cc        — DuckDB Value → MariaDB Field conversion
│
├── runtime/
│   ├── duckdb_manager.h/cc       — DuckdbManager singleton, DuckDB instance lifecycle
│   ├── duckdb_context.h/cc       — DuckdbThdContext: per-THD connection + transactions
│   ├── duckdb_autoinc.h/cc       — finds, names and drops AUTO_INCREMENT sequences
│   ├── duckdb_change_log.h/cc    — what a DDL statement committed, for crash recovery
│   ├── duckdb_checkpoint.h/cc    — one attempt at a checkpoint, and its turn before new transactions
│   ├── duckdb_macro.h/cc         — creates the SQL functions at startup, also when column defaults use them
│   ├── duckdb_query.h/cc         — base text wrappers and dedicated MariaDB AST stream
│   ├── mariadb_dialect.h/cc      — registration, scoped variable lookup, SELECT AST extraction
│   ├── mariadb_dialect_expression.cc — expression grammar/transformers
│   ├── mariadb_dialect_select.cc — SELECT grammar/transformers
│   ├── mariadb_dialect*_test.cc  — standalone parser/lifecycle/parity tests
│   ├── duckdb_mysql_compat.h/cc  — C++ UDFs for MySQL function compatibility
│   ├── duckdb_mariadb_tz.h/cc    — MariaDB time zone rules: UNIX_TIMESTAMP, CONVERT_TZ, casts to TIMESTAMPTZ
│   ├── cross_engine_scan.h/cc    — _mdb_scan table function + replacement scan
│   ├── fiber_context.h/c         — stackful coroutine (fiber) primitives
│   ├── fiber_scan.h/cc           — fiber-based MariaDB scan for cross-engine queries
│   ├── delta_appender.h/cc       — batch DML via Appender API + temp tables; DT stage merge
│   ├── dt_native_stage.h/cc      — DT native decode of row events into staged rows
│   ├── dt_checkpointer.h/cc      — DT background checkpoints and table compaction
│   └── dt_copy_size.h/cc         — size of a table and of its live rows for compaction
│
├── common/
│   ├── duckdb_config.h/cc        — global sysvar definitions
│   ├── duckdb_charset_collation.h/cc
│   ├── duckdb_timezone.h/cc
│   ├── duckdb_types.h/cc         — DatabaseTableNames, path parsing
│   ├── duckdb_log.h/cc           — logging control
│   ├── duckdb_handler_errors.h   — error code constants
│   ├── mariadb_lexical_guard.h/cc — bounded source lexical preflight/normalization
│   └── row_helpers.h             — byte-level row reading utilities
│
├── cmake/                        — DuckDB build integration (ExternalProject_Add)
└── third_parties/duckdb/         — upstream DuckDB submodule (v2.0.1)
```
