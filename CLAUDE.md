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

RPM builds (`-DRPM=1`, including `build.sh -p rpm`) do not install or package the MTR suite in this release, avoiding file conflicts with `MariaDB-test`. Non-RPM builds retain suite installation; testing current source tests on RPM systems requires explicitly providing that suite rather than assuming it came from the plugin package.

`run_mtr.sh` tests the installed plugin, not automatically `build/ha_duckdb.so`; it copies source tests into the installed suite before each run and copies results back only with `-r`. After building/installing the matching plugin, run `./run_mtr.sh -a -j 4`. Local RelWithDebInfo verification on 2026-11-10 passed all 57 runs after updating expected type/error rendering for the DuckDB pin; 1 test requires a debug build and 24 remain disabled. This is not coverage of the disabled scenarios or a full release/security gate.

MTR can exit 0 and print `All tests were successful` even when its internal state check fails. For cleanup regressions, use `--check-testcases` and also inspect the output for `MTR's internal check` or `Check of testcase failed for:`; the exit code alone is insufficient.

Installed MTR can also test a source suite and the freshly built plugin without installation: run `mtr` from the installed `mariadb-test` directory with an absolute `--suite` path, a fresh `--vardir` under `build/`, and `--mysqld=--plugin-dir=<source>/build`. The installed runner splits suite names at `-`, so source paths containing dashes need a dash-free symlink for `--suite`. Preserve the suite's utf8mb4 server charset/collation settings when running this way.

`mdev_42299_rpl` covers grouped InnoDB-to-DuckDB replication and rejection of optimistic/aggressive parallel apply. It requires the matching server/SDK with `HTON_REQUIRES_RPL_GROUP_COMMIT_BARRIER`. Its final table comparison runs after stopping SQL workers, rather than assuming that a position wait alone drains all parallel engine commits.

The separate original-scale workload runner is `mysql-test/duckdb/sysbench_mdev_42299.py`. Run it as root with an existing empty output directory: `python3 mysql-test/duckdb/sysbench_mdev_42299.py "$(mktemp -d /tmp/mdev42299.XXXXXX)"`. Defaults are eight tables of ten million rows, sixteen sysbench clients at a target 400 TPS, and conservative phases of 600 seconds with eight workers and 60 seconds with sixteen workers, preceded by short optimistic-mode rejection probes. It streams the dump into the replica, retains data and logs, and stops only its own servers. It uses the installed primary, the patched server at `/git/DuckdbBuildOf_mdb-w-duckdb/sql/mariadbd`, and `build/ha_duckdb.so`; it caps DuckDB memory at 8 GiB and stops on low resources. Default verification compares row counts and ID/K sums; `--verify-full` additionally streams hashes of all columns. `--rows`, `--seconds`, and `--seconds16` allow a small smoke run, which is not original-scale coverage.

On this branch `DUCKDB_CDC` is bundled in `ha_duckdb.so` by default (`DUCKDB_CDC=ON`; explicitly set OFF to omit it). Runtime enablement defaults to OFF. The packaged `duckdb.cnf` keeps `plugin-maturity=gamma` and loads the engine and existing function plugins by name, without autoloading CDC. Load CDC explicitly with `plugin-load-add=DUCKDB_CDC=ha_duckdb.so`; its descriptor in `ha_duckdb.cc` is now gamma, so no maturity relaxation is required. The descriptor label does not establish production readiness. Code is in `cdc/`; implementation status, startup configuration and limitations are in `docs/cdc-daemon-plugin-implementation-plan.md`. It needs a PIC Connector/C static archive whose symbols stay private in the final module; do not replace this with a second-libc `dlmopen` namespace. Build/run the excluded targets `duckdb_cdc_spool_test`, `duckdb_cdc_ddl_test`, and `duckdb_cdc_events_test`. The separate `python3 -B mysql-test/duckdb/cdc_binlog_gate.py` and `python3 -B mysql-test/duckdb/cdc_plugin_integration.py` tests create retained isolated datadirs; their binary paths, ports and TLS test certificates are specified in the scripts. They do not install or restart the system server. Additional excluded unit targets are `duckdb_cdc_ddl_recovery_test` and `duckdb_cdc_metrics_test`. `python3 -B mysql-test/duckdb/cdc_ddl_recovery_integration.py` uses held table locks and owned-process SIGKILL to test journal restart boundaries without production fault-injection knobs. `cdc_benchmark.py` is a separate actual-CDC dual-target sysbench smoke harness with streamed verification and resource guards; its current 1M-row cap is not an 80M performance gate. Queue lag metrics describe known spool state, not a confirmed upstream head; checkpoint timing includes implicit engine flush and is not pure DeltaAppender timing. Group fsync is independent of apply batching: `Run`/`flush_group` in `cdc/plugin.cc` publish received/pending state only after `Spool::AppendBatch` (`cdc/spool.cc`) returns durable success. Startup settings `duckdb_cdc_spool_group_timeout_ms`/`duckdb_cdc_spool_group_bytes` default to 1000 ms/4 MiB; buffered counters are not durable queue counters. `duckdb_cdc_spool_group_test` wraps fsync and tests failure/publication boundaries; `python3 -B mysql-test/duckdb/cdc_spool_group_integration.py` covers RAM-group kill/replay, byte/timer thresholds and stop/resume. Wait for actual source coordinates, not just received==applied, when checking catch-up. The CDC path does not require the native-replication group-barrier server patch. In particular, the older `mdev_42299_rpl` test is not a regression gate for an unpatched server after that patch is reverted.

Package builds need an OpenSSL-built Connector/C PIC static archive and client headers (`libmariadb-dev` from the MariaDB SDK repository or `MariaDB-devel`), plus ZLIB development files (`zlib1g-dev` / `zlib-devel`); the CDC configure link probe rejects incompatible client libraries. The archive remains private and must not become a dynamic `libmariadb.so` dependency. `python3 -B mysql-test/duckdb/cdc_package_smoke.py <extracted-package-root>` tests the actual packaged config/module under gamma, explicit experimental CDC loading with runtime OFF, persistent rows and clean shutdowns. Use `--server`, `--install-db`, and repeated `--install-db-arg` when testing against an isolated matching server/SDK rather than the system installation. The `repl` branch is included in the package workflow push trigger. `build.sh -p` explicitly enables CDC even when an old cache has it OFF; direct CMake users with such a cache need an explicit ON or removal of that entry to pick up the new default. Standalone package configuration falls back to `etc/my.cnf.d` only if the SDK leaves `INSTALL_SYSCONF2DIR` undefined.

Table filtering stage 3 uses startup `duckdb-cdc-include-tables`, mutually exclusive with legacy `duckdb-cdc-database`; unset differs from explicit empty. `Run()` (`cdc/plugin.cc`) creates `TableSelection` and SHA256-binds canonical rules/case mode into checkpoint/spool identity; `ReadMap()`/`DecodeSelected()` (`cdc/events.cc`) project qualified rows and repair STMT_END/CRC32. Standalone DDL GTID/QUERY reaches `Applier::Impl::Ddl()` (`cdc/applier.cc`), which calls `PlanFilteredDdl()` (`cdc/ddl.cc`) to parse the full existing whitelist before classifying scopes. Selected DDL uses journal/barrier, proven excluded DDL updates checkpoint only; unknown grammar fails closed even on excluded objects. Rename across selection or selected cross-schema rename is unsupported. `Snapshot()` in `cdc/applier.cc` uses explicit database/table and case-aware actual catalog names. `Run()` waits for source-case verification before calling public `Applier::Recover()` (`cdc/applier.cc`); pending journal SQL is reclassified against the same filter, and metrics_ready stays 0 until recovery completes. Legacy Init-time recovery remains unchanged. CREATE/ALTER post-exec without marker stays ambiguous; IF NOT EXISTS is not schema repair. Raw spool includes excluded data, not a security boundary. Metadata source_database is empty in filtered mode; no silent migration/reset of old bindings. Build/run `duckdb_cdc_table_filter_test`, `duckdb_cdc_filter_events_test`, `duckdb_cdc_ddl_test`; CRC32 is shared in `cdc/crc32.h`. Set `CDC_TEST_TARGET_BINARY=/usr/sbin/mariadbd CDC_TEST_SOURCE_BINARY=/usr/sbin/mariadbd` for installed-13 runs of `cdc_table_filter_integration.py` and `cdc_table_filter_ddl_integration.py` under `mysql-test/duckdb/`. The latter covers qualified/context scope, skipped DDL with journal locked, rename boundaries, prior-DML prefix, prepared/done/unmarked crash recovery, ambiguous ALTER and source-case mismatch before journal replay. Migration, general SQL classification, selected/filtered counters and performance gates remain deferred.

CDC benchmark caps requested rate at 2000, preserving other resource/size/time guards. Use `--source-server`/`--target-server` for the matching SDK (legacy target default is still 11.4), `--table-filter` for cdc_bench.*. `--reuse <clean-artifacts>` uses retained datadir/spool in place with NEW empty output, verifies old final hashes/checkpoint/versions, preserves P0, and skips install/prepare/dump/load. It mutates physical fixture data, not old summaries; it is not a general restore framework. `main()` in `mysql-test/duckdb/cdc_benchmark.py` calls `parse_workload(..., mysql_counters=True)` (`cdc_benchmark_stats.py`): sysbench1.0.20 classifies zero-affected DML as OTHER; verify total query conservation plus explicit retry ROLLBACK/codes, not blindly write=4*T. Stats tests19/reuse tests7. `ReadAfter(..., &full)` (`cdc/spool.cc`) reports serialized-budget fullness under its mutex; `Run()` (`cdc/plugin.cc`) skips timeout only for full batches, retaining partial-tail timeout. Unit budgets/ASan and `cdc_batch_ready_integration.py`36 checks cover it. Initial 32×2000/600s on 80k rows had source2003.26/apply1800.65 and growing lag, drain73.37s (`/tmp/cdc-32x2000.iuLjIt/`). Authorized fixed rerun REUSED those data: source1998.99, steady apply2002.59, applied age1.57→1.66s(max2.65), drain2.643s (`/tmp/cdc-32x2000-fixed.PI2BzJ/`). Hashes/counters/fence/clean exits match. Its original runner status FAIL is retained because old accounting misclassified no-op updates; offline corrected validation passes in analysis.json/analyze_comparison.py. Do not call the raw run an automatic pass, overwrite original evidence, or silently rerun. Approximately2k handled on this fixture is not max/80M/production capacity.

CDC local SQL-service sessions are intentionally not ordinary client threads waited by MariaDB connection shutdown. Stop/join them in the existing engine `quack_pre_shutdown()` callback in `ha_duckdb_quack.cc`, before server/plugin cleanup; do not rely only on daemon/engine deinit or overwrite the Quack callback. `python3 -B mysql-test/duckdb/cdc_shutdown_order_gdb.py` deterministically pauses checkpoint SQL under non-stop GDB and verifies full engine teardown waits for it; it reproduced the original crash before the fix. `cdc_active_shutdown_integration.py` covers five held-checkpoint-lock active shutdown/restart cycles. Both retain isolated artifacts. Full benchmark reruns and the separate sysbench ignored-query accounting issue are not covered merely by these lifecycle tests.

CDC fault campaign 2026-11-29 (`/tmp/cdc-resilience.9LmxXm/campaign-summary.json`) passed 811 integration assertions on installed13.2.2 plus standalone spool/group EIO/CRC/tail/capacity/SIGKILL units and ASan/UBSan. New guarded `mysql-test/duckdb/cdc_fault_recovery_integration.py` (83 checks) covers owned-source SIGSTOP/reconnect, two source SIGKILLs with uncommitted mixed transactions, and source+target crash with durable backlog and target-first/offline-source restart. Run with `CDC_TEST_SOURCE_BINARY=/usr/sbin/mariadbd CDC_TEST_TARGET_BINARY=/usr/sbin/mariadbd`. Existing active-shutdown22/GDB23/filtered-DML237/filtered-DDL341/group33/legacy72 also passed; GDB prerequisite now respects target binary override. Tests create fresh small fixtures and retain logs; never target retained performance datadirs or system services. No product-code fix was needed. This is process-crash recovery, not power-loss/real ENOSPC/drive-failure/network-partition testing or a sustained 2000-TPS fault soak.

The standalone `ha_table_exists_compat_test` checks all three supported `ha_table_exists` signatures, argument forwarding and both existence results without starting MariaDB. Build and run it with `cmake --build build --target ha_table_exists_compat_test -j 4 && ./build/common/ha_table_exists_compat_test`. The shared adapter is in `common/ha_table_exists_compat.h`; its callers are `prepare_table()` in `duckdb_udf_wrappers.cc` and `compat_table_engine()` in `bridge/acl_compat.h`.

## Architecture

All engine code is in the `myduck` namespace (except `ha_duckdb` which is in global scope per MariaDB handler convention).

> **Doc convention:** when this file (or a code comment) names a specific API to describe control flow (e.g. `SELECT_LEX::print()`), it must also name the file/function where that API is actually called. If no call site can be pointed to, describe the behavior instead of naming the API — do not imply a code path that isn't there.

### Key components

- **`ha_duckdb`** (`ha_duckdb.cc/h`) — MariaDB `handler` subclass. Entry point for all storage engine operations (open, close, read, write, DDL). Implements row-at-a-time interface for MariaDB, translating to DuckDB batch operations.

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

- **SELECT/source pushdown is an AST handoff.** `extract_source_query()` and the select/unit factories in `ha_duckdb_pushdown.cc` apply lexical eligibility and retain SELECT text or extract an INSERT ... SELECT tail. `init_scan()` calls `duckdb_stream_mariadb_query()` in `runtime/duckdb_query.cc`: configure under the base dialect, parse once through `parse_mariadb_statement()`, restore the base dialect, then `Submit(unique_ptr<SQLStatement>)`. There are no top-level syntax rewrites, requoting, or text-submission retries on this path. The dedicated streaming helpers assume the factories have preflighted the source; the parser/AST helper alone is not a lexical or authorization boundary.
- **Direct UPDATE/DELETE still use SQL text.** Their original-source preflight runs before transaction registration/appender flush; the generic `duckdb_query()` wrappers retain identifier requoting and their execution checks.
- **Generated SQL and fragments remain separate.** Generated DDL/DML/configuration, appender flushes, and administrative `run_in_duckdb()` SQL use the base DuckDB dialect and retain `backticks_to_double_quotes()` where required. DDL default-expression text is read by `get_default_expr_from_vcol_defs()` in `convertor/ddl_convertor.cc` from `TABLE_SHARE::vcol_defs`, not printed locally. Cross-engine per-table conditions use `COND::print()` in `ha_duckdb_pushdown.cc`; `build_synthetic_select()` / `fiber_scan_func()` in `runtime/fiber_scan.cc` embed those fragments in a query parsed and executed by **MariaDB**, not by the DuckDB dialect.

Factory eligibility refusal returns `nullptr` and permits MariaDB's normal row interface, which may itself reject an unsupported plan. A late dialect parse/bind/execute error is an error, never a retry through text execution. `next_row()` fetches streaming chunks; `end_scan()` releases the stream and clears cross-engine/interrupt state. The select-handler destructor also clears that state if metadata sending fails before the framework reaches `end_scan()` (`ha_duckdb_pushdown.cc`). There is no source-based rescan cache; any future rescan support must retain/copy the AST rather than parse again.

`mariadb_query_has_lexical_mismatch()` has a THD/charset wrapper in `runtime/duckdb_query.cc` and a bounded preflight in `runtime/mariadb_dialect.cc`. It refuses unsupported comment/dollar-quote forms, quote boundaries/classes, literal prefixes, malformed regions, and encoding cases even under `NO_BACKSLASH_ESCAPES`. Double-quoted code tokens require `ANSI_QUOTES`; otherwise SELECT declines pushdown, preventing a MariaDB string from becoming an unauthorized DuckDB column reference. Non-ASCII eligible text is also checked with `Parser::NormalizeSQLString()` before handoff; changed or invalid text is refused without a PEG parse. The ASCII preflight remains allocation-free. Non-boundary backslash value differences retain the existing parity policy.

Security audit at DuckDB pin `5406f514e6a` (2026-11-10): `DuckdbManager::Initialize()` (`runtime/duckdb_manager.cc`) locks configuration but does not disable `enable_external_access`. An isolated server reported it as `true`; a SUPER-only `run_in_duckdb()` call read a freshly created harmless canary file. This is the remaining MDEV-40613 hardening/coverage gap, not proof of unprivileged SQL injection. `duckdb_v2_migration.test` does not assert that setting, so a green MTR suite does not establish that external I/O is disabled. `duckdb_identifier_escaping.test` covers MDEV-40653 including a double-quoted schema name; `duckdb_peg_pushdown.test` covers the MDEV-41018 double-quoted WHERE fallback and low-privilege hash/dollar smuggling in all four ANSI_QUOTES/NO_BACKSLASH_ESCAPES combinations. `duckdb_default_value_injection.test` matches the MDEV-40610 Jira testcase: a CREATE-only user, without FILE/SUPER, supplies the crafted literal DEFAULT; the test asserts marker-file absence and exact default-value round-trip. That covers literal defaults, not all expression-default or generated-fragment cases. See `docs/security-model.md` for the authorization boundary and residual risks.

Resolved shadow/authorization defect: `finalize_current_time()` in `runtime/mariadb_dialect_expression.cc` now emits the SQL-value `FunctionExpression` (`current_date` / `get_current_time` / `get_current_timestamp`, the same nodes `Binder::GetSQLValueFunction()` builds for the bare keyword) for parenthesized CURRENT_DATE()/TIME(n)/TIMESTAMP(n). It previously built a `ColumnRefExpression`, which DuckDB's binder resolves to a same-named user column if one exists — a local probe returned an ungranted `current_date` column through `SELECT CURRENT_DATE()`. A function node is not shadowable by a column, so no column-grant bypass. Regressions: `duckdb_current_time_shadow.test` (low-privilege column-grant + shadow columns, end-to-end) and the shadow/precision fixtures in `runtime/mariadb_dialect_expression_test.cc`. Note: the **bare** (no-parens) `CURRENT_DATE` form is handled by base DuckDB, which still resolves it through a shadowable column reference; the engine's grammar only overrides the parenthesized forms, so the bare form remains a separate upstream-behavior consideration.

See `docs/mariadb-duckdb-incompatibilities.md` for known function name rewrites and type mapping issues.

Phase 3 finalizes the matcher graph in `MariadbMatcherFactory` (`runtime/mariadb_dialect.cc`) through the matcher-factory API before publication: consume terminal overrides once, install native Identifier memoization, build the root, compute FIRST sets, and initialize list chains. The later root lookup by DuckDB must remain idempotent with the empty base override map. Recheck this lifecycle and native memoized-terminal list on submodule bumps. No DuckDB core patch or post-publication matcher mutation is used.

### DuckDB source and patches

DuckDB source is at `third_parties/duckdb/`, pinned to `cb5673685153159d22bf1042ab444273c9ad268a` (an upstream development revision of 2026-11-12, not a tagged release), built without local patches. New database files use the v2.0.0 storage format; the source pin is not the original v2.0.0 tag. See `docs/mariadb-peg-dialect-migration-design.md` for implementation status, parser-only and limited end-to-end measurements, and the still-open corpus/concurrency/tail-latency/release-margin gates. The Quack extension (`third_parties/duckdb-quack/`, MDEV-41383) is built from a staged copy with `patches/duckdb-quack/*` applied; see `Quack.MD`. Statically linked extensions are listed in `cmake/duckdb_extensions.cmake` and in `_DUCKDB_LINKED_EXTENSIONS` in `cmake/duckdb.cmake`, which renders DuckDB's static extension loader template into `duckdb_static_extension_loader.c`; `DuckdbManager::Initialize()` calls `duckdb_register_static_extensions()` before opening the database. Other compatibility is handled at runtime via `duckdb_mysql_compat.cc`. The build produces a static library; `_GLIBCXX_DEBUG` is explicitly undefined in CMakeLists.txt to avoid ABI mismatch with MariaDB's debug build.

### Configuration

`duckdb.cnf` — MariaDB config snippet that loads `ha_duckdb.so`. Installed to `/etc/my.cnf.d/`.
