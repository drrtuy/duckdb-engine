# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## What This Is

DuckDB storage engine plugin for MariaDB. Creates tables with `ENGINE=DuckDB` that store data in DuckDB's columnar format and execute analytical queries through DuckDB's vectorized engine. The server-tree location is `storage/duckdb/`; this repository builds out of tree against an installed MariaDB plugin SDK.

## Build

```bash
# Build + install + start MariaDB, preserving the existing datadir
./build.sh -n -S -t Debug

# CI mode (build only, no install)
./build.sh -c -t Debug

# Build a DEB package (rpm and tgz are also supported)
./build.sh -p deb -t RelWithDebInfo
```

The out-of-tree build uses the installed MariaDB plugin SDK and defaults to `./build` (`build.sh`, override with `--build-dir`). Use `-n` when installing to preserve the existing datadir; without it the script deletes and reinitializes that directory. DuckDB is built from `third_parties/duckdb/` via `ExternalProject_Add` and merged into `libduckdb_bundle.a`.

## Tests (MTR)

Tests use MariaDB's MTR (MySQL Test Runner) framework. Test files live in `mysql-test/duckdb/t/` with expected results in `mysql-test/duckdb/r/`.

```bash
# Run a single test
./run_mtr.sh create_table_column

# Run and record new expected output
./run_mtr.sh -r create_table_column

# Run all tests
./run_mtr.sh -a

# Run against an externally running MariaDB
./run_mtr.sh -e create_table_column

# Run all against extern server
./run_mtr.sh -a -e
```

The standalone PEG dialect test covers Phases 0–3 and is excluded from the default build. Build and run it without installing the plugin or starting MariaDB:

```bash
cmake -S . -B build
cmake --build build --target mariadb_dialect_test -j 4
./build/runtime/mariadb_dialect_test
```

The test wraps the pinned DuckDB PEG transformer entry with the linker to count actual parses, including a positive control using debug reparse verification. Its mangled symbol in `runtime/CMakeLists.txt` must be rechecked on DuckDB API bumps. Production code has no parser counters. Phase 1 adds a table-driven lexical corpus and asserts that preflight itself never invokes the PEG parser. The integration regression is `mysql-test/duckdb/t/duckdb_lexical_guard.test`. The `mariadb` dialect is registered and warmed in `DuckdbManager::Initialize()` (`runtime/duckdb_manager.cc`), and Phase 3 SELECT/source pushdown uses it through `duckdb_stream_mariadb_query()` (`runtime/duckdb_query.cc`). The new integration regression is `mysql-test/duckdb/t/duckdb_peg_pushdown.test` (including column-grant and Unicode-normalization safety cases). Phase 2 grammar deltas live in `runtime/mariadb_dialect_expression.cc` and `runtime/mariadb_dialect_select.cc`, applied by `MariadbDialect::ApplyGrammarChanges()` in `runtime/mariadb_dialect.cc`. Paired tests compare ASTs, result rows/types, byte-exact column names, error categories, and parameter order against normalized base SQL. Public PEG transformer headers require the submodule's `third_party/utf8proc/include` as a private include path. Run `./build/runtime/mariadb_dialect_test --benchmark` for warmed parser-only p50/p95/p99 measurements; this does not measure MariaDB end-to-end latency or old text-rewrite cost.

SELECT-dialect bitwise `^` is transformed by `finalize_xor()` in `runtime/mariadb_dialect_expression.cc` into the system-qualified `__mariadb_bit_xor` vector function; `register_mariadb_compat_functions()` in `runtime/duckdb_mysql_compat.cc` registers it. The resolver preserves signed/unsigned 64-bit operands without a common signed cast, accepts in-range HUGEINT integer literals, and rejects noninteger operands rather than adopting DuckDB conversion semantics. Coverage is in `runtime/mariadb_dialect_expression_test.cc` and `mysql-test/duckdb/t/duckdb_bit_xor.test`. Base DuckDB power semantics remain unchanged. The THD overload of `mariadb_query_has_lexical_mismatch()` in `runtime/duckdb_query.cc` enables operator-`^` refusal for UPDATE/DELETE commands in the bounded scanner in `common/mariadb_lexical_guard.cc`; the existing direct-DML preflight in `ha_duckdb.cc` rejects them before transaction registration or appender flush. Quoted text and ordinary comments retain their existing eligibility, while SELECT/source pushdown keeps XOR support. The regression is `mysql-test/duckdb/t/duckdb_bit_xor_dml.test`.

RPM builds (`-DRPM=1`, including `build.sh -p rpm`) do not install or package the MTR suite in this release, avoiding file conflicts with `MariaDB-test`. Non-RPM builds retain suite installation; testing current source tests on RPM systems requires explicitly providing that suite rather than assuming it came from the plugin package.

`run_mtr.sh` tests the installed plugin, not automatically `build/ha_duckdb.so`; it copies source tests into the installed suite before each run and copies results back only with `-r`. After building/installing the matching plugin, run `./run_mtr.sh -a -j 4`. The last recorded run (RelWithDebInfo, 2026-11-10) passed 57 runs. The suite holds 126 `*.test` files (counted on 2026-12-30), 24 listed in `mysql-test/duckdb/disabled.def`; three enabled tests (`create_table_column_timestamp`, `create_table_constraint`, `cross_engine_scan_error`) need a debug build and are skipped otherwise. This is not coverage of the disabled scenarios or a full release/security gate.

Local working-tree verification on 2026-12-19 used MariaDB 13.2.2 and Debug plugin/DuckDB builds at DuckDB pin `8d78114e90a5`: the repeated full MTR run passed 80 enabled runs with `--parallel=2 --check-testcases`, with three server-debug-only skips and existing disabled tests excluded. Later coercion guards passed a fresh targeted `user_variables` / `unix_timestamp_time_zone` run and `mariadb_dialect_test`. An earlier four-worker run failed the time-dependent `now_ok` comparison; reruns passed without changing its expectation, not with an established root-cause fix. This suite did not cover the cross-engine user-variable defect below; see `docs/architecture.md` for verification scope.

For include-only edits, rebuild the affected targets and run the standalone dialect test. Local clangd 21.1.8 `--check` also exercised refactoring actions and failed `ExtractFunction` / `ExpandDeducedType` checks despite successful compilation; repeating the code-diagnostic check with `--clang-tidy --tweaks=none --compile-commands-dir=build` reported zero errors for both changed expression files. This filters refactoring actions, not lint diagnostics; do not suppress unused-include warnings to obtain a clean check.

MTR can exit 0 and print `All tests were successful` even when its internal state check fails. For cleanup regressions, use `--check-testcases` and also inspect the output for `MTR's internal check` or `Check of testcase failed for:`; the exit code alone is insufficient.

Installed MTR can also test a source suite and the freshly built plugin without installation: run `mtr` from the installed `mariadb-test` directory with an absolute `--suite` path, a fresh `--vardir` under `build/`, and `--mysqld=--plugin-dir=<source>/build`. The installed runner splits suite names at `-`, so source paths containing dashes need a dash-free symlink for `--suite`. Preserve the suite's utf8mb4 server charset/collation settings when running this way.

The standalone `ha_table_exists_compat_test` checks all three supported `ha_table_exists` signatures, argument forwarding and both existence results without starting MariaDB. Build and run it with `cmake --build build --target ha_table_exists_compat_test -j 4 && ./build/common/ha_table_exists_compat_test`. The shared adapter is in `common/ha_table_exists_compat.h`; its callers are `prepare_table()` in `duckdb_udf_wrappers.cc` and `compat_table_engine()` in `bridge/acl_compat.h`.

## Architecture

All engine code is in the `myduck` namespace (except `ha_duckdb` which is in global scope per MariaDB handler convention).

> **Doc convention:** when this file (or a code comment) names a specific API to describe control flow (e.g. `SELECT_LEX::print()`), it must also name the file/function where that API is actually called. If no call site can be pointed to, describe the behavior instead of naming the API — do not imply a code path that isn't there.

### Key components

- **`ha_duckdb`** (`ha_duckdb.cc/h`) — MariaDB `handler` subclass. Entry point for all storage engine operations (open, close, read, write, DDL). Implements row-at-a-time interface for MariaDB, translating to DuckDB batch operations.

Handler fallback in `ha_duckdb.cc` uses `DataTable::InitializeScan()` / `DataTable::Scan()` with an independent `NativeScan` per handler, not a materialized `SELECT *` result or a SQL result stream. `rnd_init()` registers the THD transaction before opening the cursor; the cursor retains the storage and shared checkpoint lock. `rnd_end()` / `close()` release it. Memory includes the current chunk's variable-width payload and storage pins, so this is not a fixed byte limit or a guarantee against all OOMs. SELECT/source fallback emits one warning per query ID on actual `rnd_init()`, using reasons recorded by the pushdown factories. `warn_select_fallback()` in `runtime/duckdb_context.cc` temporarily disables warning escalation only for that diagnostic, so strict INSERT ... SELECT does not fail because of the warning. Regression coverage is in `streaming_select.test`.

- **`DuckdbManager`** (`duckdb_manager.cc/h`) — Singleton owning the `duckdb::DuckDB` instance. Created once at plugin init, creates connections for each thread. Database file stored as `duckdb.db` in MariaDB data directory.

- **`DuckdbThdContext`** (`duckdb_context.cc/h`) — Per-thread context holding a `duckdb::Connection`, transaction state, and appenders. Attached to MariaDB's THD. Manages BEGIN/COMMIT/ROLLBACK lifecycle and session variable propagation (timezone, optimizer flags, collation).

- **DDL/DML Convertors** (`ddl_convertor.cc/h`, `dml_convertor.cc/h`) — Translate MariaDB SQL structures (TABLE, Field, Alter_info) into DuckDB-compatible SQL strings. Handle identifier quoting differences (MariaDB backticks → DuckDB double quotes) and type mapping.

- **`DeltaAppender`** (`delta_appender.cc/h`) — Batched write path. Accumulates INSERT/UPDATE/DELETE rows using DuckDB's Appender API into a temporary buffer table, then flushes as a single DuckDB DML statement at commit time. `DeltaAppenders` manages per-table appender instances.

- **Select handler / Query pushdown** (`ha_duckdb_pushdown.cc/h`) — Implements MariaDB's `select_handler` interface for eligible SELECT, whole set-operation units, and INSERT ... SELECT source tails with a non-DuckDB target. Registered via `hton->create_select` and `hton->create_unit`. Supports pure-DuckDB queries and cross-engine joins; passes one parsed AST to the streaming executor.

- **Cross-engine scan** (`cross_engine_scan.cc/h`) — Enables DuckDB to read from non-DuckDB tables (e.g. InnoDB) during cross-engine joins. Registers a `_mdb_scan` table function and a replacement scan callback in DuckDB. Uses a thread-local registry of external tables.

- **Type mapping** (`duckdb_types.cc/h`) — Converts between MariaDB field types and DuckDB types. `store_duckdb_field_in_mysql_format()` reads DuckDB values back into MariaDB row format.

- **Function wrappers** (`duckdb_udf_wrappers.cc`) — Function plugins (`duckdb_load_*`, `duckdb_export_*`, `duckdb_checkpoint`, ...) that build one fixed DuckDB statement from validated arguments, so operators do not need `run_in_duckdb()` (`duckdb_udf.cc`). Access rules are in `docs/security-model.md`, section 7.

- **Quack server** (MDEV-41383, `Quack.MD` is the design doc) — serves the DuckDB database over the Quack protocol to MariaDB accounts. `quack_guard/` is a DuckDB-side module (no MariaDB headers): TLS listener, session registry, pre-bind statement gate, post-bind plan gate, catalog filter, counters. `bridge/` implements its `QuackAuthorizer` interface (`quack_guard/include/quack_guard/authorizer.hpp`) on MariaDB accounts, roles and grants, running every ACL call on one worker thread with a background THD. `ha_duckdb_quack.cc` starts and stops it, logs its audit events and exposes its status variables (the `duckdb_quack_*` settings are defined in `ha_duckdb.cc`); `DuckdbManager` owns the guard and the listener. Off by default (`duckdb_quack_enabled`). Unit tests: configure with `-DDUCKDB_UNIT_TESTS=ON`, run `build/quack_guard/quack_guard_test`; MTR: `quack_*.test`.

### SQL generation conventions

DuckDB follows the SQL standard and delimits identifiers with **double quotes**, not backticks.

SQL reaches DuckDB by these routes:

- **SELECT/source pushdown is an AST handoff.** `extract_source_query()` and the select/unit factories in `ha_duckdb_pushdown.cc` apply lexical eligibility and retain SELECT text or extract an INSERT ... SELECT tail. Without user variables, `init_scan()` calls `duckdb_stream_mariadb_query()` in `runtime/duckdb_query.cc`: configure under the base dialect, parse once through `parse_mariadb_statement()`, restore the base dialect, then `Submit(unique_ptr<SQLStatement>)`. There are no top-level syntax rewrites, requoting, or text-submission retries on this path. The dedicated streaming helpers assume the factories have preflighted the source; the parser/AST helper alone is not a lexical or authorization boundary.
- **Direct UPDATE/DELETE still use SQL text.** Their original-source preflight runs before transaction registration/appender flush; the generic `duckdb_query()` wrappers retain identifier requoting and their execution checks.
- **Generated SQL and fragments remain separate.** Generated DDL/DML/configuration, appender flushes, and administrative `run_in_duckdb()` SQL use the base DuckDB dialect and retain `backticks_to_double_quotes()` where required. DDL default-expression text is read by `get_default_expr_from_vcol_defs()` in `convertor/ddl_convertor.cc` from `TABLE_SHARE::vcol_defs`, not printed locally. Cross-engine per-table conditions use `COND::print()` in `ha_duckdb_pushdown.cc`; `build_synthetic_select()` / `fiber_scan_func()` in `runtime/fiber_scan.cc` embed those fragments in a query parsed and executed by **MariaDB**, not by the DuckDB dialect.

Read-only `@var` pushdown snapshots values from fixed `Item_func_get_user_var` objects in `prepare_user_variable_statement()` (`ha_duckdb_pushdown.cc`), retaining MariaDB's preparation-time binlog handling. That helper parses once with an explicit, scoped thread-local lookup; `finalize_user_variable()` (`runtime/mariadb_dialect_expression.cc`) builds typed AST constants, never interpolated SQL. The handler passes that AST to the streaming helper without reparsing. Scalar wrappers prevent GROUP/ORDER constants from becoming positional references; VARCHAR uses an intrinsic single-child COALESCE wrapper to retain temporal string-literal coercion. Assignment, routines/UDFs, unknown function shapes, subqueries, non-conventional/prepared execution, DECIMAL wider than 38 digits, unsupported text encodings/collations, and unsupported mixed-type coercions conservatively fall back. Temporal string comparisons accept canonical, validated values only. The lexical guard is unchanged; double-quoted variable names still require ANSI_QUOTES, and backslash-escaped names fall back. Regressions: `user_variables.test` and the standalone dialect tests. `streaming_select.test` deliberately includes `SLEEP(0)` in its fallback probes so read-only variable support cannot silently remove native-handler coverage.

MariaDB 11.4 SDK compatibility: `Lex_ident_user_var` is unavailable there. `prepare_user_variable_statement()` (`ha_duckdb_pushdown.cc`) matches exact snapshot names directly and otherwise compares records returned by `my_hash_search()` on `thd->user_vars`. Collation comparison alone is insufficient: MariaDB 11.4's hash also requires equal byte lengths, so `résumé` and `resume` are distinct despite its accent-insensitive collation. Do not replace the hash lookup with a hard-coded collation or `system_charset_info`: newer servers use a different identifier collation. `user_variables.test` covers repeated ASCII and quoted Unicode names differing in case, and checks accent equivalence against values obtained by native SET.

Known cross-engine user-variable defect: `ha_duckdb_select_handler::init_scan()` (`ha_duckdb_pushdown.cc`) separately prints external-table WHERE fragments containing `@var`; `FiberScanState::init()` / `fiber_scan_func()` (`runtime/fiber_scan.cc`) execute them in a background THD without copying the parent user variables. The outer AST snapshot does not fix that text channel. A scratch join over DuckDB/InnoDB tables containing ids 1,2,3 returned COUNT 2 for `i.id>1`, 0 for `i.id>@cut` with `@cut=1` and RYOW OFF, and 2 with RYOW ON. This query can be accepted without a fallback warning; it is a known wrong-result gap, not a safe refusal or fixed bug. The existing 80-run suite missed it. The reproducer and mode tradeoffs are in `docs/mariadb-duckdb-incompatibilities.md#cross-engine-predicate-caveat`.

Factory eligibility refusal returns `nullptr` and permits MariaDB's normal row interface, which may itself reject an unsupported plan. A late dialect parse/bind/execute error is an error, never a retry through text execution. `next_row()` fetches streaming chunks; `end_scan()` releases the stream and clears cross-engine/interrupt state. The select-handler destructor also clears that state if metadata sending fails before the framework reaches `end_scan()` (`ha_duckdb_pushdown.cc`). There is no source-based rescan cache; any future rescan support must retain/copy the AST rather than parse again.

`mariadb_query_has_lexical_mismatch()` has a THD/charset wrapper in `runtime/duckdb_query.cc` and a bounded preflight in `common/mariadb_lexical_guard.cc`. It refuses unsupported comment/dollar-quote forms, quote boundaries/classes, literal prefixes, malformed regions, and encoding cases even under `NO_BACKSLASH_ESCAPES`. Double-quoted code tokens require `ANSI_QUOTES`; otherwise SELECT declines pushdown, preventing a MariaDB string from becoming an unauthorized DuckDB column reference. Non-ASCII eligible text is also checked with `Parser::NormalizeSQLString()` in that common-layer helper before handoff; changed or invalid text is refused without a PEG parse. The ASCII preflight remains allocation-free. Non-boundary backslash value differences retain the existing parity policy.

Security audit at DuckDB pin `5406f514e6a` (2026-11-10): `DuckdbManager::Initialize()` (`runtime/duckdb_manager.cc`) locks configuration but does not disable `enable_external_access`. An isolated server reported it as `true`; a SUPER-only `run_in_duckdb()` call read a freshly created harmless canary file. This is the remaining MDEV-40613 hardening/coverage gap, not proof of unprivileged SQL injection. `duckdb_v2_migration.test` does not assert that setting, so a green MTR suite does not establish that external I/O is disabled. `duckdb_identifier_escaping.test` covers MDEV-40653 including a double-quoted schema name; `duckdb_peg_pushdown.test` covers the MDEV-41018 double-quoted WHERE fallback and low-privilege hash/dollar smuggling in all four ANSI_QUOTES/NO_BACKSLASH_ESCAPES combinations. `duckdb_default_value_injection.test` matches the MDEV-40610 Jira testcase: a CREATE-only user, without FILE/SUPER, supplies the crafted literal DEFAULT; the test asserts marker-file absence and exact default-value round-trip. That covers literal defaults, not all expression-default or generated-fragment cases. See `docs/security-model.md` for the authorization boundary and residual risks.

Resolved shadow/authorization defect: `finalize_current_time()` in `runtime/mariadb_dialect_expression.cc` now emits the SQL-value `FunctionExpression` (`current_date` / `get_current_time` / `get_current_timestamp`, the same nodes `Binder::GetSQLValueFunction()` builds for the bare keyword) for parenthesized CURRENT_DATE()/TIME(n)/TIMESTAMP(n). It previously built a `ColumnRefExpression`, which DuckDB's binder resolves to a same-named user column if one exists — a local probe returned an ungranted `current_date` column through `SELECT CURRENT_DATE()`. A function node is not shadowable by a column, so no column-grant bypass. Regressions: `duckdb_current_time_shadow.test` (low-privilege column-grant + shadow columns, end-to-end) and the shadow/precision fixtures in `runtime/mariadb_dialect_expression_test.cc`. Note: the **bare** (no-parens) `CURRENT_DATE` form is handled by base DuckDB, which still resolves it through a shadowable column reference; the engine's grammar only overrides the parenthesized forms, so the bare form remains a separate upstream-behavior consideration.

See `docs/mariadb-duckdb-incompatibilities.md` for known function name rewrites and type mapping issues.

Phase 3 finalizes the matcher graph in `MariadbMatcherFactory` (`runtime/mariadb_dialect.cc`) through the matcher-factory API before publication: consume terminal overrides once, install native Identifier memoization, build the root, compute FIRST sets, and initialize list chains. The later root lookup by DuckDB must remain idempotent with the empty base override map. Recheck this lifecycle and native memoized-terminal list on submodule bumps. No DuckDB core patch or post-publication matcher mutation is used.

### Iceberg lake tables (MDEV-41384)

`-DWITH_DUCKDB_LAKE=ON` (off by default; `-DDUCKDB_LAKE_DEPS_PREFIX=<prefix>` for roaring, jansson, snappy, zlib, lzma, bzip2, zstd) links DuckDB's `avro` and `iceberg` extensions, whose pins are included from DuckDB's own `.github/config/extensions/{avro,iceberg}.cmake` in `cmake/duckdb_extensions.cmake`; their sources are fetched when DuckDB is configured, and avro-c is built with `-std=gnu17` (GCC 15 defaults to gnu23, which it does not compile under). `libavro.a` and `libduckdb_cpp_api.a` must be on the link line (`cmake/duckdb.cmake`). With `duckdb_lake_enabled=ON` (startup-only; plugin init fails on a build without the option) `lake_init()` (`runtime/duckdb_lake.cc`, called from `DuckdbManager::Initialize()` before the configuration lock) sets `secret_directory` (mode 0700), creates `__mdb_lake.catalogs` in `__duckdb.db` and re-attaches each registered catalog as `__lake_<name>`; an unreachable catalog is a warning. Before each re-attach `lake_init()` applies `lake_check_endpoint()` (`common/duckdb_lake.cc`, the rule `lake_check_url()` in `duckdb_udf_wrappers.cc` also uses) with the current `duckdb_remote_url_prefixes` to the catalog URI and to the `oauth2_server_uri` it reads from the secret's `duckdb_secrets()` line; a refused catalog is skipped with a warning and stays registered. A prefix removed at runtime does not detach an attached catalog. `duckdb_lake_{secret_create,secret_create_token,secret_drop,attach,detach}()` (`duckdb_udf_wrappers.cc`, all SUPER, URLs checked against `duckdb_remote_url_prefixes`) manage them. `CREATE TABLE ... LAKE_CATALOG/LAKE_SCHEMA/LAKE_TABLE` (`ha_table_option_struct`, `hton->table_options`, `create_lake_table()` in `ha_duckdb.cc`) validates the columns against `DESCRIBE` of the Iceberg table and creates a DuckDB view named like the MariaDB table, so SELECT pushdown is unchanged. Lake tables are read-only: `lake_refuse_write()` (`ha_duckdb.cc`), called from `external_lock()` / `start_stmt()` before transaction registration, refuses any write lock with `ER_OPEN_AS_READONLY` (INSERT, REPLACE, LOAD DATA, UPDATE, DELETE, TRUNCATE, also with no rows to write) and any ALTER TABLE; `write_row()`, `update_row()`, `delete_row()`, the direct-DML hooks, `truncate()` and `check_if_supported_inplace_alter()` keep their own refusals as a backstop, and `create_lake_table()` refuses to run under ALTER. `lake_attach_sql()` (`runtime/duckdb_lake.cc`) attaches the catalog `READ_ONLY`, so DuckDB also refuses writes sent through `run_in_duckdb()`. There is no lake code in the convertors or the delta appender. DROP and RENAME (also `ALTER TABLE ... RENAME TO`, which does not lock the table) act on the view; `ha_duckdb::rename_table()` (`ha_duckdb.cc`) only builds `ALTER VIEW ... RENAME TO` for a lake table and then shares the flush, execution, per-rename commit and `refused_rename` failure bookkeeping of an ordinary rename. `create_lake_table()` runs `FieldConvertor::check()` on every field (no `CreateTableConvertor::check()` on that path), so non-UTF-8 and invisible columns are refused before the catalog is asked. A lake table has no DuckDB storage, so the handler fallback (`rnd_init()` → `open_lake_scan()`) streams `SELECT` over the view on a connection of its own instead of using `NativeScan`'s `DataTable` cursor; this serves MariaDB views, CTAS and `mariadb-dump`. That connection is a KILL QUERY / `max_statement_time` target only while it is inside DuckDB: `myduck::ScanInterruptWindow` (`runtime/duckdb_context.h`) registers it around `Submit` in `open_lake_scan()` and around each `Fetch` in `rnd_next()`, and `DuckdbThdContext::interrupt()` interrupts every registered scan next to the pushdown window. The default secret directory `.duckdb_lake_secrets` is in the data directory; `lake_init()` passes it to the server's `ignore_db_dirs_append()` so it is not listed (and logged) as a database. `mysql-test/duckdb/t/duckdb_lake_disabled.test` covers the off state. `duckdb_lake_readonly.test` covers the enabled path (write refusals, unchanged catalog metadata location, handler-path reads, rename commit/undo, column validation, cancellation of a handler-path read, restart with a revoked or empty allow-list, secret statements kept out of the `duckdb_log_options` query log via the `logged` argument of `duckdb_query_interruptible()` in `runtime/duckdb_query.cc`); it is skipped unless `DUCKDB_LAKE_TEST_URI` names an Iceberg REST catalog filled by `mysql-test/duckdb/include/lake_fixture.py` (PyIceberg), so CI does not run it. It passed locally on 2027-01-01 against `apache/iceberg-rest-fixture` with the MariaDB 11.4.14 SDK (see `docs/tutorials/iceberg-lake-tables.md`). The refusal of a secret's token endpoint at restart has no MTR case (catalog and token URL share the fixture's host); it was checked by hand with a `localhost` token URL against a `127.0.0.1` catalog. `lake_options()` in `common/duckdb_lake.cc` reads `TABLE_SHARE::option_struct` or, from MariaDB 12.3, `option_struct_table`, whichever the headers declare; the 12.3/13.2 compile was not run locally. Linking the extensions changes DuckDB's "Did you mean" suggestions, which `duckdb_peg_pushdown.test` masks.

### DuckDB source and patches

DuckDB source is at `third_parties/duckdb/`, pinned to `8d78114e90a53823803660bf821f6073ac87da8c` (`v2.0.1`), built without local patches. New database files use the v2.0.0 storage format. HTTPFS uses DuckDB v2.0.1's pin `f71cfdb4bff85b9e15b1f3b842d9aa395aff0167`, which already includes the explicit-move compatibility fix; the old local HTTPFS patch is no longer applied. If FetchContent conflicts while carrying old applied patches across a pin update, preserve that checkout and configure the nested DuckDB build with a fresh `FETCHCONTENT_BASE_DIR` instead of resetting it. The PEG dialect migration's measurements and open release gates (corpus, concurrency, tail latency, release margin) are not written up in this repository. The Quack extension (`third_parties/duckdb-quack/`, MDEV-41383) is built from a staged copy with `patches/duckdb-quack/*` applied; see `Quack.MD`. Statically linked extensions are listed in `cmake/duckdb_extensions.cmake` and in `_DUCKDB_LINKED_EXTENSIONS` in `cmake/duckdb.cmake`, which renders DuckDB's static extension loader template into `duckdb_static_extension_loader.c`; `DuckdbManager::Initialize()` calls `duckdb_register_static_extensions()` before opening the database. Other compatibility is handled at runtime via `duckdb_mysql_compat.cc`. The build produces a static library; `_GLIBCXX_DEBUG` is explicitly undefined in CMakeLists.txt to avoid ABI mismatch with MariaDB's debug build.

### Configuration

`duckdb.cnf` — MariaDB config snippet that loads `ha_duckdb.so`. Installed to `/etc/my.cnf.d/`.

## Engine/CDC repository boundary

`foundry` includes the engine-owned CDC staging/native/checkpointer implementation,
not the daemon sources, reader, spool or Connector/C linkage. The daemon is a
separate repository. Do not merge its private ancestry into public engine refs.
The local extracted repository is `/git/duckdb-cdc`; the integration archive is
`/git/duckdb-engine-integration-private`. Neither is a build dependency.

The release in `VERSIONS` is `2.0.1-3`, the first with plugin API 10 (the unreleased
`2.0.1-2` build carried 9); engine and daemon maturity remain STABLE.
MariaDB SDK passes its numeric plugin VERSION to CMake `project()`, so root CMake
passes `2.0.1` there and `cmake/duckdb-release.cmake` restores the full release in
plugin metadata and package versions (RPM release 3). DuckDB's upstream version
remains v2.0.1. Require the exact engine/daemon release and server SDK match.
Contract/ownership details, the DT stage path, the stage report and table
compaction are in `docs/architecture.md`.

Configure normally, then stage only the SDK without a host install:
`cmake --install build --prefix "$PWD/build/sdk" --component duckdb-sdk`.
The consumer uses `-Dduckdb-engine_DIR=$PWD/build/sdk/share/cmake/duckdb-engine`.
API fixtures now live in `common/plugin_api_{probe,fake_engine,test}.cc`; build
`duckdb_plugin_api_test`, `cdc_api_probe`, `cdc_api_legacy_engine` and
`cdc_api_bad_engine` explicitly. The standalone validation executable is
`build/duckdb_plugin_api_test`. Public builds never require a sibling `cdc/`.
Run `python3 -B common/plugin_release_test.py` for the standalone release adapter
regressions, including preservation of the SDK's server RPM release independently
of plugin revision 2. A local MTR run must not force `utf8mb4_general_ci`: current
suite expectations use the installed server's default utf8mb4 collation.
MariaDB views are structurally refused by both pushdown factories and stay in
MariaDB; `pushdown_paren` covers this without generating CTE text.

`runtime/fiber_context_test.cc` is a standalone unit (no DuckDB) and runs in the `api-contract` CI job. Until `1c22818` its `continue_after_done` check failed on x86-64 GCC (50/51 checks): the ASM continuation path had no inactive-context guard like the ucontext implementation, so continuing a finished fiber jumped to a stale return address. That commit fixed the x86_64, i386 and aarch64 variants; the unit passes 51/51 on x86-64 (2026-12-21). It has not been run on i386 or aarch64 from this tree. `runtime/dt_native_stage_test.cc` and `runtime/dt_copy_size_test.cc` link the DuckDB library, so they are built and run by the `unit-tests` CI job (`-DDUCKDB_UNIT_TESTS=ON`, targets `dt_native_stage_test`, `dt_copy_size_test` and `fiber_context_test`).
