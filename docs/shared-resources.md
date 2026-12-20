# Shared Resources Between MariaDB Client Connections (DuckDB Engine)

## Architecture Overview

All MariaDB threads sharing DuckDB tables operate against a **single `duckdb::DuckDB` instance** managed by the `DuckdbManager` singleton. Each thread (THD) receives its own `duckdb::Connection` with an independent transaction context.

```
┌─────────────────────────────────────────────────┐
│          DuckdbManager  (singleton)              │
│  ┌───────────────────────────────────────────┐  │
│  │  duckdb::DuckDB                           │  │
│  │  • catalog (schemas, tables, functions)   │  │
│  │  • buffer pool / block manager            │  │
│  │  • WAL                                    │  │
│  │  • temp directory (swap)                  │  │
│  └─────────────────────┬─────────────────────┘  │
└────────────────────────┼────────────────────────┘
                         │ CreateConnection()
        ┌────────────────┼────────────────┐
        ▼                ▼                ▼
  Connection #1    Connection #2    Connection #3
  (THD A)          (THD B)          (THD C)
```

## Shared (global)

| Resource | Location | Notes |
|----------|----------|-------|
| `duckdb::DuckDB` instance | `DuckdbManager::m_database` | Single database file `duckdb.db` |
| Persistent catalog (schemas, tables) | inside DuckDB | All connections read/write the same tables |
| Buffer pool / memory allocator | inside DuckDB | Instance-wide DuckDB-managed memory budget; not a cap on total server RSS |
| WAL (write-ahead log) | on disk | One WAL per instance |
| Temp/swap directory | on disk | Shared spill area |
| SQL macros (adddate, datediff, …) | DuckDB catalog | Registered once at init |
| C++ UDFs (`register_mariadb_compat_functions`) | DuckDB catalog | Registered once at init |
| Table function `_mdb_scan` + replacement scan | DuckDB catalog | Cross-engine scan infrastructure |
| `Duckdb_share` (per TABLE_SHARE) | `Handler_share` | Contains `THR_LOCK` for MariaDB table-level locking |
| Global sysvar values | `duckdb_config.h` globals | `memory_limit`, `max_threads`, `checkpoint_threshold`, etc. |

## Per-connection (isolated)

| Resource | Location | Notes |
|----------|----------|-------|
| `duckdb::Connection` | `DuckdbThdContext::m_con` | Own `ClientContext` + transaction state |
| Transaction (BEGIN/COMMIT/ROLLBACK) | inside Connection | MVCC-isolated snapshots |
| Temporary tables (`CREATE TEMPORARY TABLE`) | Connection's temp catalog | Invisible to other connections |
| `DeltaAppenders` (batch DML buffers) | `DuckdbThdContext::m_appenders` | Temp tables + Appender per target table |
| Session settings (timezone, collation, optimizers) | `DuckdbThdContext` cached fields | Propagated to DuckDB via `SET` on change |
| `BatchState` | `DuckdbThdContext::batch_state` | Insert-only vs mixed batch mode |
| Native handler scan (`NativeScan` / `TableScanState`, `DataChunk`) | `ha_duckdb` instance fields | Independent per-open-handler cursor using the THD transaction; no SQL `QueryResult` collection |
| Pushed SELECT stream | `ha_duckdb_select_handler::query_stream` | SQL result stream on the THD connection; distinct from native handler cursors |
| Read-only MariaDB variable snapshot | Factory-retained SELECT AST | Values captured from the parent THD; the parser lookup is scoped/thread-local, not a shared DuckDB variable registry |
| Thread-local external table registry | `tls_external_tables` | Cross-engine scan; set/cleared per query |

## Sharing within one THD

All open DuckDB handlers and appenders for one MariaDB THD share
`DuckdbThdContext::m_con`. This is not one connection per table. A DuckDB
`ClientContext` has one active SQL query, so replacing each fallback table scan
with a SQL result stream would let a second scan or DML cancel the first stream.

Instead, `ha_duckdb::rnd_init()` / `rnd_next()` in `ha_duckdb.cc` use
`DataTable::InitializeScan()` / `DataTable::Scan()` with a separate
`TableScanState` per handler and the existing THD transaction. Pending appender
data is flushed into that transaction before initialization, not committed to
another connection. The native cursors do not occupy the active SQL-query slot;
their chunk, storage reference and shared checkpoint lock are released by
`rnd_end()` / `close()` in the same file.

Memory still includes variable-width data in each current chunk, storage pins,
shared buffer-pool pressure, and MariaDB's own execution buffers. More cursors
mean more live state. This removes full-result materialization from the handler
scan; it is neither per-tenant memory isolation nor a fixed per-query byte limit.
See [the fallback path](architecture.md#path-5-table-scan-fallback-rnd_).

The read-only variable snapshot applies to the top-level DuckDB AST only. A
fiber-based external-table query uses a different THD whose user variables are
not populated from that snapshot; the
[known cross-engine predicate defect](mariadb-duckdb-incompatibilities.md#cross-engine-predicate-caveat)
must not be mistaken for session-state isolation working correctly end to end.

## Concurrency Implications

- **Reads** are MVCC-isolated: each connection sees a consistent snapshot.
- **Writes** to the same persistent table from multiple connections are serialized by DuckDB's internal write lock (single-writer model in DuckDB).
- **Temporary tables** are fully private — no naming collisions between sessions possible.
- **MariaDB THR_LOCK** in `Duckdb_share` gates concurrent access at the MariaDB handler level (read/write lock per table).
- **Buffer pool pressure** is shared: one connection doing a large scan can evict pages needed by another.
