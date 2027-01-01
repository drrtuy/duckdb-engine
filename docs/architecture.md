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
2. `DuckdbManager::CreateInstance()` / `Initialize()` (`runtime/duckdb_manager.cc`) register the statically linked extensions and the `mariadb` dialect, create an empty DuckDB instance, register the C++ UDFs on it via `register_mariadb_compat_functions()` (`runtime/duckdb_mysql_compat.cc`) and `register_mariadb_time_zone_functions()` (`runtime/duckdb_mariadb_tz.cc`), and only then attach `duckdb.db` in the MariaDB datadir: what the file holds may use these functions.
3. A temporary connection warms the dialect by calling `parse_mariadb_statement(..., "SELECT 1")` (`runtime/mariadb_dialect.cc`). It restores the base dialect before generated initialization SQL. All per-THD connections reuse the compiled grammar; compilation failure fails initialization.
4. Creates the SQL macros for MySQL compatibility (`adddate`, `datediff`, `curdate`, `convert_tz`, `substring_index`, `strcmp`, `mid`, etc.) with `create_macro()` (`runtime/duckdb_macro.cc`). A macro that column defaults use is replaced only when its definition changed; the defaults are then set again.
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
- an explicit `FOR SYSTEM_TIME` clause, because DuckDB does not implement
  MariaDB system-versioning syntax;
- an explicit reference to an invisible column, including references in the
  select list, `WHERE`, `HAVING`, `GROUP BY`, `ORDER BY`, join conditions, and
  window `PARTITION BY` / `ORDER BY` specifications;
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

Generated DDL/DML, configuration, appender flushes, internal scans, and `run_in_duckdb()` remain under the base DuckDB dialect. Direct whole-statement UPDATE/DELETE remain text paths with original-source lexical checks before transaction registration/appender flush. Their errors and text execution are not a fallback for SELECT parsing.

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

The fiber runs on the same OS thread as DuckDB. TLS (`current_thd`, `my_thread_var`) is swapped around fiber spawn/continue calls. The per-table condition is printed by `COND::print()` in `external_scan_condition()` (`ha_duckdb_pushdown.cc`); `build_synthetic_select()` / `fiber_scan_func()` (`runtime/fiber_scan.cc`) build and execute the synthetic query through MariaDB. This fragment channel is distinct from the top-level DuckDB AST handoff.

**Conditions.** `external_scan_condition()` (`ha_duckdb_pushdown.cc`) builds
the WHERE of the synthetic SELECT from the WHERE, the ON clauses and the grouped
columns in HAVING, with the column names of the base table. From an OR it takes
the parts on this table when every branch has one. It leaves out what the
background THD cannot repeat: user and system variables, subqueries, stored and
loadable functions, non-deterministic functions, functions of the session that
do not depend on a column, and conditions
with columns of other tables. An ON condition of an outer join that surrounds
another outer join is taken only if it rejects NULL, when the inner join can
fill the table with NULL. A WHERE condition above a derived table that MariaDB
materializes (DISTINCT, GROUP BY) is printed for the table below it, with the
base column names, when it uses only plain columns of that table, grouped ones
if the select is grouped, and no string column if rows are deduplicated; a CTE,
a UNION, LIMIT, ROLLUP and window functions are left out
(`columns_below_derived()`). `FiberScanState::init()` copies the settings that
change how the text is read or what a function returns, and the start time of
the statement, from the session.

DuckDB applies its own filters unless it is certain that the scan has applied
them: `columns_filtered_by_scan()` lists the columns that only printed
conditions reach, directly or through a chain of other columns, and the
`pushdown_complex_filter` of `_mdb_scan` drops a filter only if it is not
volatile and all its columns are in that list. A condition that was not printed,
such as an OR over two tables, `RAND() < 0` or `d.id = 2` next to a join on
`id`, therefore stays with DuckDB. A value that DuckDB and MariaDB compare
differently, such as a YEAR with two digits or an INET4 address, can then lose
rows.

A use of a table also gets the conditions of another use when only the rows
that satisfy them can reach the result (`external_scan_conditions()`). `binding_of_rows()` collects the equalities that
every row of the use must meet to count: its ON clauses, the WHERE and inner ON
of its select and of the selects around it, a top-level `IN` subquery, and the
equalities above a DISTINCT or GROUP BY derived table. When they set a unique
key of the two uses equal, or the integer columns of the condition, the rows are
the same ones. So a self join, LEFT JOIN, EXISTS, IN or repeated CTE on the key
does not read the whole table for the use without a condition. A use that no
equality ties to the filtered one, such as an uncorrelated `max()` subquery, is
read in full.

A table that the query reads several times with different conditions is given a
name of its own for each use in the DuckDB statement, so that every use is
scanned with its own WHERE. The uses are matched by their order in the text and
their aliases; if they do not match, the table is scanned with the OR of the
conditions, or without a WHERE if one of the uses has none. The copies of a CTE
that is referenced more than once share one scan. If only some of them have a
condition and it is not a comparison of integers, the SELECT is not pushed down.

The background SELECT does not queue behind statements that wait for the session:
it takes metadata and table locks with high priority and reads a table that was
flushed while the session has it open. `KILL` and `max_statement_time` of the
session stop it. Its own reading ignores the server's row, size and time limits,
and it does not count in `Com_select` and similar counters. `INSERT ... SELECT`
that reads its own target in an engine without transactions is not pushed down,
because the statement keeps that table locked. A scan that cannot start is an
error rather than an empty result, and so is a background SELECT that would read
anything but its one table.

**Names.** The registry is keyed by database and table name. DuckDB looks into
its own catalog first, without case and without knowing MariaDB's temporary
tables, so `external_name_conflict()` declines pushdown when DuckDB has a table
where the query names an external one (by its database, or where an unqualified
name is searched), or when two tables of one SELECT go by the same alias and
both are external or a column is written with database and table, which DuckDB
cannot bind to a replaced table. A temporary table is always read through the
session's own handler, because the background THD cannot open it.

#### Pushdown modes: `duckdb_cross_engine_ryow`

For an eligible query, the session variable `duckdb_cross_engine_ryow`
(default `OFF`) selects how external (non-DuckDB) tables are read; an active
`LOCK TABLES` / prelocked mode (`thd->locked_tables_mode != LTM_NONE`) also
makes the session read the tables itself, so the fiber's background THD does
not block on locks held by the session. `is_read_by_session()`
(`ha_duckdb_pushdown.cc`) decides this per table: temporary tables are always
read this way, and in the default mode a condition on a YEAR, temporal or INET
column of such a table leaves the statement to MariaDB. With RYOW or
`LOCK TABLES`, the session's scan itself checks a condition of one table that
DuckDB would read differently (a YEAR or INET column, a DATE compared with a
date and time), when the scan is certain to have applied it
(`conditions_of_session_read()`); DuckDB does not apply it again. The session reads each table while the
query runs, chunk by chunk, the columns that DuckDB asks for. A handler serves
one scan at a time, so when DuckDB opens a second scan of a table before the
first has ended, the rest of the first one is read into a
`ColumnDataCollection`. One lock serves all the session's scans of a
statement, because their tables share its transaction. Eligibility is checked
first: when the session reads the tables itself, an external table containing
any invisible column makes the factory decline pushdown.

| Aspect | `duckdb_cross_engine_ryow = OFF` (default) | `duckdb_cross_engine_ryow = ON` |
|---|---|---|
| Scan mechanism | fiber runs a synthetic `SELECT … WHERE …` via `run_synthetic_select()` (`handle_select()`) | `ha_rnd_init` / `ha_rnd_next` on the parent handler |
| Transaction | separate background-THD transaction | parent THD's transaction |
| Visibility | the fiber runs in a *separate transaction* (background THD) with the session's isolation level and lock wait timeout and a snapshot of its own: with REPEATABLE READ it also shows what others have committed since the parent's snapshot; the parent's uncommitted writes are **not** visible unless the level is READ UNCOMMITTED | **Read-Your-Own-Writes**: the parent's uncommitted writes are visible |
| MariaDB optimizer for the external table | yes — range/index access, ICP (`idx_cond_push`), range-filter pushdown, index choice | no — plain full table scan |
| Conditions | the fiber's WHERE; DuckDB applies what that does not prove | DuckDB applies them, except those the scan checks itself |
| DuckDB `projection_pushdown` | `true` | `true` |

`_mdb_scan` sets `filter_pushdown = false`, so it does not apply DuckDB's
`input.filters`; it takes the conditions that the fiber applies in
`pushdown_complex_filter` instead. Projection pushdown is on in both modes; the
session reads the columns in the table's read set.

Tradeoffs of `ON`: RYOW at the cost of losing the external engine's range/index
access and `idx_cond_push` for that table (it becomes a full scan). Note that
`cond_push` (engine condition pushdown) is unavailable for InnoDB/Aria/MyISAM/
RocksDB regardless of mode — only ICP is, and only in the `OFF` (fiber) path.

#### Future: index access / `idx_cond_push` in the RYOW path

The session reads the whole table. The scan runs with the statement's own
`Item` tree at hand, so it could check the conditions that
`external_scan_condition()` finds and use an index range for them. DuckDB must
keep applying the conditions of a table that the session reads.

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
in `ha_duckdb.cc`). For all other types, for names that columns swap, for a new
`CHECK` and for an added column whose rows need different values, the server
copies the table, so the values are those that MariaDB would give, with its
errors and `sql_mode`. Other sessions can read the table meanwhile but not write
to it (`HA_NO_ONLINE_ALTER`), and `LOCK=NONE` gives error 1846. DT asks for a
shared lock instead (`replace_lock_none()`).

A copy continues the ids of `AUTO_INCREMENT` (`next_id()`, `return_ids()`).
DuckDB cannot drop, rename or change a table that a FOREIGN KEY references, so
the copy of a table with FOREIGN KEYs gets them when it takes the place of the
table: `replace_table()` in `runtime/duckdb_foreign_key_tables.cc` creates the
tables that depend on it again, with their rows, in one DuckDB transaction.
Before it begins, `lock_changed_tables()` waits for the transactions that write
to those tables or to their parents. A transaction that began before such an
ALTER of a parent ended and then writes to its child gets error 1213 and has to
be run again.
Such a table cannot be renamed, and a column that a key uses cannot be dropped.

Table partitioning is disabled with `HTON_NO_PARTITION`; both
`CREATE TABLE ... PARTITION BY` and `ALTER TABLE ... PARTITION BY` are rejected
before MariaDB creates a partition handler or starts the table-copy protocol.

DROP DATABASE: `duckdb_drop_database()` → `DROP SCHEMA IF EXISTS "db"`.

#### AUTO_INCREMENT sequences

An AUTO_INCREMENT column takes its ids from a DuckDB sequence named
`mdb_autoinc_<table>` when the table is created. The sequence keeps its name when
the table is renamed, so the engine finds it through the column default. If the
name is taken by a renamed table, a new table gets a number added to it.

Reserving a block takes several queries. When a block is used up and the statement
asks for many ids, the next one is twice as large, up to 16 ids per row of the
statement and 16384 in all (`duckdb_autoinc_cache_size` if that is more). A
statement of one row keeps `duckdb_autoinc_cache_size`. A block of a column
with a narrow range is at most 1% of what is left of it, or what the statement
needs, and not below 8. The unused ids of a block are lost when the table is
closed.

A row that brings its own id does not move the sequence. `Duckdb_share` therefore
remembers the highest id that INSERT or UPDATE gave a row
(`Duckdb_share::note_given_id()`) and drops cached ids up to it, and
`ha_duckdb::move_sequence()` moves the sequence with `setval()`, at most once per
transaction, and not after the transaction has taken a block from it. An UPDATE
that DuckDB runs as one statement does not move it: the next block reads
`max(id)`. The first move after the table is opened also looks for higher stored
ids. A table that is closed in the middle of a transaction loses the ids of that
transaction which did not move the sequence, and another session can get one of
them; the commit then fails with a duplicate key. Fewer moves do not prevent the
DuckDB 2.0 fault where a large transaction that uses one sequence again crashes
the server: each further block is another use.

`reserve_autoinc_block()` compares each new block with the highest given id and
with `max(id)` of the table, which covers rows from older versions. Rows that
DuckDB itself writes, or that an older snapshot does not show, are not seen by a
block that is already cached, nor by the block `move_sequence()` takes after its
first check, and can collide with it. `ALTER TABLE ... AUTO_INCREMENT=N` and
`TRUNCATE` set the sequence too. A sequence ends at 9223372036854775807; ids
above it, in a BIGINT UNSIGNED column, follow `max(id)`. An `ALTER TABLE` above
that number is an error (a copying ALTER of such a table is refused as a whole),
and `CREATE TABLE` above it starts at 9223372036854775807.

After a crash, or once the table is closed (restart, `FLUSH TABLES`, `RENAME
TABLE`), ids of deleted or rolled-back rows can be given again, also after the
transaction has ended. An id
set by UPDATE can be given again after the table is closed, if its row is not
committed or was deleted.

#### Table names

DuckDB keeps the case of a name but compares names without it. With
`lower_case_table_names=0` MariaDB can ask for `orders` when DuckDB has `Orders`.
`find_in_catalog()` returns the stored name, and only an exact match is dropped.
Databases that differ only in case share a DuckDB schema, which
keeps the name of the first one. A match belongs to the other database if
MariaDB has a DuckDB table of that name there, and is not exact then. Before it
drops a table that MariaDB does not know in one of them, `DROP TABLE` takes a
metadata lock on the name in the others, without waiting: a table of that name
there may be in the middle of a rename.

MariaDB's DDL log decides what a crash leaves. So every step of `CREATE`,
`DROP` and `RENAME` commits in DuckDB at once, and the log's undo or redo after
a restart does the rest. `CREATE TABLE ... SELECT` commits with its rows at
the end of the copy, before the log closes. `CREATE TABLE` over a table that only DuckDB has is
refused through `discover_table_existence`, before the log knows of it: the
undo would drop that table.

`ALTER TABLE` in place changes the DuckDB table and writes the version of the new
definition into its comment, in one DuckDB transaction. After a crash the log
asks `check_version` which definition DuckDB has.

`CREATE TABLE`, and `ALTER TABLE` with a table copy, refuse a name that DuckDB
already has. So rows left over from a crash do not come back in a new table.
`DROP TABLE` removes such a table, or a view, if MariaDB has no DuckDB table of
that name in this database or in one that differs only in case.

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
In a table without a primary key they use the DuckDB row id of the row that the
server has read, so only that row changes, also among equal rows and with NULL
values. Such changes are not batched. A `NOT NULL UNIQUE` key of a table without
a declared primary key is the primary key for MariaDB, so this does not apply:
rows are found by that key, and statements that have to read a row again by
position or key stay refused, since DuckDB does not enforce it. A table with a column named `rowid` or
with an `INET4`/`INET6` column has no usable row id or values: its rows are
found by the values of all columns, which skips rows with NULL values and
changes all copies of equal rows.

The rows of a batch are written set by set: first the old keys of the statement
go, then its new rows come. Rows of row events are valid one after another
instead, so there the last image of a key wins (`DeltaAppender::m_in_order`).
On a table where REPLACE does not look for the taken key itself (see
[Statements that meet a taken key](#statements-that-meet-a-taken-key)), a
batched REPLACE row drops the rows buffered for its key before it
(`DeltaAppender::append_row_replace()`). It also takes the place of a stored row
only when the batch of that table already has updates or deletes; otherwise the
stored key is a duplicate error. If such a batch has inserted rows or changed
keys, it is written before the first REPLACE row, so that a duplicate among them
is reported there.

A batched UPDATE is one that the server runs row by row, for example with
row-based logging or a trigger on the table, while `duckdb_dml_in_batch` is ON.
It is refused at the row that shows it gives a key to a row while another row
of the same statement has it (`DeltaAppender::refuses_update()`), with keys
compared by the collation of their columns. Applied one by one, the removal of
the later row's old key would remove the new row. DuckDB writes in the order of
the stored rows and InnoDB in key order, so a shift such as `SET id = id - 1`
can be refused here and accepted by InnoDB; moving the keys through a free
range works. Taking the key of a row whose key the statement does not change,
also one that it updated before taking the key, is found only when the batch is
written, at the latest at COMMIT, and then the whole transaction is rolled back,
other engines included. Without a primary key in
DuckDB (`duckdb_ignore_pk`) there is no such check: of the rows that a batch
adds with one key, by INSERT or a key change, only the last image stays, so an
UPDATE that changes keys can lose rows.

A SELECT that DuckDB runs writes the batch first if it reads a table with
batched rows (`DuckdbThdContext::reads_buffered_rows()`). If a batch cannot be
written, the transaction is marked invalid and the buffer is dropped
(`lose_transaction()`).

INSERTs of one transaction share a batch. If one fails, its rows are taken out
of the batch again. DuckDB has no savepoints: if a failed statement has already
changed DuckDB (a batch of more than 204800 rows, `duckdb_dml_in_batch=OFF`, a
duplicate key, a DuckDB table read row by row while the statement writes), the
whole DuckDB transaction is undone. Without earlier changes only its snapshot is
lost then. If it had earlier changes, it is marked invalid: later statements and
COMMIT return an error (`DuckdbThdContext::undo_statement()`).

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
- **Not crash-safe.** The replica position (`mysql.gtid_slave_pos`) and the
  DuckDB data are committed separately.

### Path 4: Direct UPDATE/DELETE (Statement Pushdown)

For single-table statements with simple WHERE (`HA_CAN_DIRECT_UPDATE_AND_DELETE`):
```
ha_duckdb::direct_delete_rows() / direct_update_rows()
  → flush_appenders()          // ensure DuckDB sees consistent data
  → take original SQL from thd_query_string()
  → send entire statement to DuckDB
  → read affected-row count from result
```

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
query logic. It does not offer indexes to the optimizer or add analytical filter
pushdown, and a fallback plan can still request an unsupported row-interface
operation.

#### Key lookups

The server reads a table with a constant key, and some joins, through
`index_read_map()` even though `index_flags()` offers no index. The engine
answers only equality on the leading columns of the primary key, and only if
DuckDB enforces that key and compares it as MariaDB does: not a `VARCHAR` key
with a PAD SPACE or case-insensitive collation, not a `CHAR` key with a
non-binary collation and not a `DECIMAL` of more than 38 digits. Integer key
columns become DuckDB filters, so whole row groups are skipped, and
`key_cmp_if_same()` checks every row that is left. A lookup by a string key reads
the whole table. Other index calls still return `HA_ERR_WRONG_COMMAND`.

#### Row positions

A sort with a TEXT column, a join in UPDATE or DELETE and similar plans read a row
again through `rnd_pos()`. The position is the DuckDB row id, so `position()`
copies nothing, and `rnd_pos()` fetches the row from the table. UPDATE and DELETE
with ORDER BY or LIMIT run this way in MariaDB, because DuckDB has no such
syntax. Fetching single rows from compressed text columns is much slower than
scanning them.

A statement that writes reads rows by key or position only if it can then name
the row: by a primary key that DuckDB enforces, or by the row id. A table
with an `INET4`/`INET6` column needs such a primary key. An UPDATE of several tables or of a join view stays
refused with ORDER BY or LIMIT, and so does an UPDATE or DELETE that writes the same table
through two aliases.

#### Checkpoints and row ids

A full checkpoint can move rows and give them other row ids. An UPDATE, a DELETE
or a row event that writes a DuckDB table therefore
takes DuckDB's checkpoint lock before it reads a row, and holds it until the
transaction ends, also if no row changes. No full checkpoint starts meanwhile,
and a manual `CHECKPOINT` fails.

Any other statement only has to keep positions valid until it ends. Only the
scans of a table that MariaDB sorts by position (`filesort_use_addons()` refuses
to keep the rows in the sort buffer, or the sort has a LIMIT, where MariaDB may
pick either way) or uses to remove
the duplicates of a semi-join, and the copy of ALTER TABLE, take DuckDB's vacuum lock, as DuckDB's own index scans do; once a
position was taken the handler keeps it until `reset()`. A checkpoint only tries
that lock and does not wait for it: while it is held it runs as a concurrent
checkpoint, which leaves row ids as they are and does not reclaim deleted rows.
Other scans take no such lock, and `position()` gives them no row id.
`rnd_pos()` holds the table lock while it fetches one row.

A full checkpoint that already runs holds the vacuum lock until it is done with
every table. A statement that needs that lock and starts meanwhile waits for it,
on any table, and `KILL` does not end that wait. So does an UPDATE or a DELETE,
which waits for the checkpoint lock.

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
  ├─ duckdb_prepare()
  │    ├─ duckdb_transaction_invalid()  // fail 2PC if DuckDB aborted
  │    └─ flush_appenders()
  │
  ├─ duckdb_commit()
  │    ├─ duckdb_transaction_invalid()  // single-engine path
  │    ├─ flush_appenders()             // safety net if prepare was skipped
  │    └─ DuckdbThdContext::duckdb_trans_commit()
  │
  └─ duckdb_rollback()
       └─ DuckdbThdContext::duckdb_trans_rollback()
```

XA transactions are rejected (`reject_xa_if_active`).

---

## Batch DML (DeltaAppender)

For bulk INSERT, the insert-only path appends directly to the target table. For mixed
INSERT/UPDATE/DELETE within a transaction:

1. Creates a **temporary table** cloning the target schema + 3 auxiliary columns (`#mdb_delete_flag`, `#mdb_row_no`, `#mdb_trx_no`).
2. Writes inserted row versions and delete markers via the `duckdb::Appender` API.
3. On `flush()` (at commit/prepare or before the table is read), deletes target rows by primary key: for row events and tables without a unique index every key in the temporary table, otherwise the keys of updated and deleted rows, and on those other tables of REPLACE rows.
4. Inserts the new rows: for row events and tables without a unique index the row with the greatest `#mdb_row_no` of each key, unless it is a delete marker; otherwise every row that is not a delete marker (after such a REPLACE, only rows later than the last marker of their key), so a taken key is a constraint error.
5. The temp table lives in the connection-local temporary catalog — invisible to other sessions.

## Rows changed by other transactions

DuckDB finds a write conflict only if two transactions change the same column of
a row or both delete it, so an UPDATE of one column and an UPDATE of another one,
or a DELETE, would both succeed and one change would be lost. The engine
therefore claims every row before it is changed: an operator is put into the
finished plan below each UPDATE and DELETE (`runtime/duckdb_row_claims.cc`), so
that no optimizer setting of a session removes it. A claim
lasts until its transaction ends, and for transactions that started before that
end. It takes one bit per row in blocks of 2048 rows, so a change of 10 million
rows takes a few megabytes.

A statement that meets a claim waits for the other transaction and starts again
on a new snapshot if its own transaction holds nothing: the statement started
it, has written nothing and no other engine takes part. This covers autocommit
statements and the first statement of a transaction, but not one in a trigger or
a function. It waits at most `duckdb_lock_wait_timeout` seconds and then gets error 1205; KILL and
`max_statement_time` end the wait. In every other case the statement gets error
1213 at once. A waiting transaction holds nothing, so two transactions cannot
wait for each other.

On the tables where they look for a taken key (see the next section), REPLACE,
`INSERT ... ON DUPLICATE KEY UPDATE` and INSERT IGNORE claim the row they find
before they use it, or the primary key they are about to add.
Only the first row of a statement can wait this way; INSERT IGNORE does not
claim a row it only skips. A later row of a multi-row upsert or REPLACE only
checks that nobody holds the new key. A plain INSERT claims nothing.

When the server updates or deletes rows one by one, as with row-based logging or
ORDER BY, it cannot start again once it has changed a row. So before it gets the
first row the engine reads the table once, claims every row that matches the
WHERE clause, and waits and starts again while nothing has been done. A held row
that does not match is not waited for. While it waits it holds no claim, so a
statement that changes many rows can be held up for a long time by steady small
changes; `duckdb_lock_wait_timeout` ends that. With LIMIT and no ORDER BY only
the first matching row is claimed, so that such a statement does not hold rows
it leaves alone. A statement whose WHERE clause gives the first primary key
column no value does not read twice: if nobody else holds a claim in the table,
it holds the whole table while it runs, and claims the rows it changes. Other
changes of its rows wait until the statement ends, or get error 1213 if their
transaction cannot wait, also for rows it leaves alone. New rows are not
stopped. This needs a
single-table UPDATE or DELETE that opens no other table and has no WHERE clause
or one that can be evaluated twice and does not ask whether a NOT NULL column IS
NULL. Every other row is claimed as it is changed, and a conflict there is error
1213.

### Claims and the order of locks

Claims live in memory, in one set for the whole server, behind one mutex. A
transaction is an owner with a start and an end number on one timeline. A claim
of another owner stands against a transaction while that owner runs, and also
if it committed after the transaction started. Claims of rolled-back owners, and
of owners that ended before every running transaction started, are dropped.

A stored row is claimed by its DuckDB row id, one bit in a block of 2048 rows. A
primary key that is about to be added is claimed by its integer value, one bit
in a block of 64 keys, apart from the rows, so two different keys never stand
against each other. A check that keeps no claim adds no entry. One owner at a
time can hold all rows of a table, only if no claim of another owner on a row of
it stands; while it does, claiming a row of that table fails.

A statement that meets a claim notes its owner. If it may wait, it closes its
scan and rolls its transaction back, so it holds no claim and no DuckDB lock,
waits for that owner to end, checking KILL and the time limit every 100 ms, and
starts again.

Locks are taken in this order:

1. MariaDB metadata locks
2. DuckDB's checkpoint lock, shared, held until the transaction ends
3. DuckDB's vacuum lock, while row positions are in use
4. DuckDB's table lock, while a scan is opened or one row is fetched
5. the claims mutex, held briefly; no other lock is taken under it

## Statements that meet a taken key

INSERT IGNORE, REPLACE, `INSERT ... ON DUPLICATE KEY UPDATE`, `LOAD DATA` with
IGNORE or REPLACE and UPDATE IGNORE must hear about a taken key before DuckDB
does, because a violated constraint would end the DuckDB transaction. The server
announces them with `HA_EXTRA_IGNORE_DUP_KEY`. The engine answers only for a
table whose single UNIQUE key is a primary key of one integer column
(`has_only_integer_key()`): `find_duplicate()` looks for a row with the same key
before each new row, and before an update that changes the key. Other tables are
written as by a plain statement. A statement that finds two stored rows with one
key, possible only with `duckdb_ignore_pk=ON`, is refused.

A new row needs no query if the index of the primary key does not hold its key,
apart from entries the transaction has deleted (`new_primary_key()`). The index
does not hold rows that are still buffered, so the appender notes their keys; if
rows were buffered before the first such statement of the transaction, they are
flushed first.

Without an index (`duckdb_ignore_pk=ON`), and before an update that changes the
key, a query is needed. It can be avoided in two ways. A new row whose key is
above all values the column has had, by the statistics of DuckDB and by the rows
of the statement, needs none; this holds only for a statement that comes before
any other write of its transaction, is not in a trigger or a function and has not
updated a row. And once the queries of a statement have taken as long as reading
all keys of the table would, `fill_key_filter()` puts the keys into a Bloom
filter. It takes about 8 MB for a million rows and 512 MB at 50 million rows,
the largest table that gets one; `duckdb_memory_limit` does not include it. The
filter lasts for one statement, and there is none inside a trigger or a function.
A row that does meet a taken key is written on its own.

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
  case- or accent-insensitive collation index, `ADD FOREIGN KEY`,
  engine switch of a child or parent, renaming either, and a
  multi-table `DROP TABLE` that drops a parent before its child or without
  it.
- **Parallel DDL.** DuckDB changes the entry of the parent when a child is
  created, altered or dropped, and two such changes at once are a conflict. So
  each takes a metadata lock on the parents before its DuckDB transaction
  begins (`lock_parents()`, `lock_own_parents()`). Do not look up an index in
  `duckdb_indexes()`: it lists the whole catalog and fails while another session
  renames any table with an index. Use `myduck::key_index()`.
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
- PRIMARY KEY → a DuckDB PRIMARY KEY constraint by default; `duckdb_ignore_pk=ON` omits it while retaining column NOT NULL declarations (unless a FOREIGN KEY child adds one, see [FOREIGN KEY constraints](#foreign-key-constraints)). This affects newly created or rebuilt tables, not existing storage. Primary key changes use ALGORITHM=COPY. DuckDB compares PRIMARY KEY values by bytes, so a key with a `NOCASE`/`NOACCENT` column gets a unique index over `lower()`/`strip_accents()` of those columns instead (`pk_index_exprs()` in `convertor/ddl_convertor.cc`). DuckDB refuses most ALTER TABLE operations while an index depends on the table, so `ha_duckdb::rename_table()` and `ha_duckdb::commit_inplace_alter_table()` (`ha_duckdb.cc`) drop the index and create it again in the same DuckDB transaction. Each rename of a `RENAME TABLE` is a DuckDB transaction of its own, committed at once, so that MariaDB's DDL log can undo it after a crash, and no table with a key is renamed twice in one DuckDB transaction, which could leave a database that does not open. Other sessions can see a list of renames half done, and a transaction started meanwhile may not find one of its tables. The log also undoes a rename that a crash kept from happening: DuckDB has the old name and not the new one, and the call does nothing. DuckDB indexes address columns by position, so it cannot drop a column that stands before an indexed one; `ha_duckdb::check_if_supported_inplace_alter()` sends such a DROP COLUMN to ALGORITHM=COPY, judging by the MariaDB primary key alone.
- ADD/DROP/CHANGE COLUMN, RENAME TABLE

### DML Convertors (`convertor/dml_convertor.cc`)
Generate INSERT/UPDATE/DELETE SQL from MariaDB row buffers.

### MySQL Compat Functions (`runtime/duckdb_mysql_compat.cc`)
~1000 lines of C++ scalar UDFs registered in DuckDB for MariaDB SQL compatibility: `oct`, `bin`, `hex`, `locate`, `addtime`, `subtime`, `regexp_replace`, `field`, `elt`, etc.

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
│   ├── duckdb_macro.h/cc         — creates the SQL functions at startup, also when column defaults use them
│   ├── duckdb_autoinc.h/cc       — finds, names and drops AUTO_INCREMENT sequences
│   ├── duckdb_checkpoint.h/cc    — one attempt at a checkpoint, and its turn before new transactions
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
