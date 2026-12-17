#include <my_global.h>
#include "sql_class.h"
#include "sql_plugin.h"
#include <mysql/plugin.h>

#include "duckdb_plugin_api.h"
#include "duckdb_manager.h"
#include "duckdb_context.h"
#include "dt_checkpointer.h"
#include "dt_stage.h"
#include "dt_native_stage.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <string>

namespace
{
std::atomic<bool> closing{false};

int Ready()
{
  return !closing.load() && myduck::DuckdbManager::IsInitialized();
}

int CatalogSnapshot(const char *database, const char *table, uint32_t folded,
                    char *buffer, size_t capacity, size_t *required)
{
  if (!database || !table || !required || folded > 1 || (capacity && !buffer))
    return DUCKDB_API_ERROR;
  *required = 0;
  if (!myduck::DuckdbManager::IsInitialized()) return DUCKDB_API_NOT_READY;
  try
  {
    auto connection = myduck::DuckdbManager::CreateConnection();
    if (!connection) return DUCKDB_API_NOT_READY;
    auto prepared = connection->Prepare("SELECT column_name,data_type,is_nullable,column_default "
        "FROM information_schema.columns WHERE table_catalog=current_database() AND " +
        std::string(folded ? "lower(table_schema)=? AND lower(table_name)=?" : "table_schema=? AND table_name=?") +
        " ORDER BY ordinal_position");
    if (prepared->HasError()) return DUCKDB_API_ERROR;
    auto result = prepared->Execute(std::string(database), std::string(table));
    if (result->HasError()) return DUCKDB_API_ERROR;
    std::string snapshot;
    while (auto chunk = result->Fetch())
      for (size_t row = 0; row < chunk->size(); ++row)
        for (size_t col = 0; col < 4; ++col)
        {
          auto value = chunk->GetValue(col, row);
          std::string cell = value.IsNull() ? "N" : "V" + value.ToString();
          snapshot += std::to_string(cell.size()) + ":" + cell;
        }
    *required = snapshot.size();
    if (capacity < snapshot.size()) return DUCKDB_API_BUFFER_TOO_SMALL;
    if (!snapshot.empty()) std::memcpy(buffer, snapshot.data(), snapshot.size());
    return DUCKDB_API_OK;
  }
  catch (...)
  {
    return DUCKDB_API_ERROR;
  }
}

void *CheckpointerStart(uint64_t wal_bytes, duckdb_checkpoint_report_fn report, uint32_t vacuum_every,
                        duckdb_checkpoint_report_fn vacuum_report, const char *swap_schema,
                        uint32_t min_dead_percent, uint64_t max_table_rows, uint64_t max_interval_ms, void *context)
{
  if (!wal_bytes || !report || (vacuum_every && !vacuum_report)) return nullptr;
  auto forward = [context](duckdb_checkpoint_report_fn target) {
    return [target, context](const myduck::CheckpointResult &result) {
      duckdb_checkpoint_report out = {result.microseconds, result.failed ? 1 : 0, result.error.c_str()};
      target(context, &out);
    };
  };
  try
  {
    return new myduck::Checkpointer(
        std::string(mysql_real_data_home) + myduck::DUCKDB_FILE_NAME + ".wal", wal_bytes,
        forward(report), vacuum_every,
        vacuum_report ? std::function<void(const myduck::CheckpointResult &)>(forward(vacuum_report))
                      : nullptr,
        swap_schema ? std::string(swap_schema) : std::string(), min_dead_percent, max_table_rows, nullptr,
        max_interval_ms);
  }
  catch (...)
  {
    return nullptr;
  }
}

void *CheckpointerStartOnline(uint64_t wal_bytes, duckdb_checkpoint_report_fn report, uint32_t vacuum_every,
                              duckdb_checkpoint_report_fn vacuum_report, const char *swap_schema,
                              uint32_t min_dead_percent, uint64_t max_table_rows, uint64_t copy_rows_per_sec,
                              duckdb_compaction_report_fn compaction_report, uint64_t max_interval_ms, void *context)
{
  if (!wal_bytes || !report || !vacuum_every || !vacuum_report || !swap_schema || !*swap_schema ||
      !compaction_report)
    return nullptr;
  auto forward = [context](duckdb_checkpoint_report_fn target) {
    return [target, context](const myduck::CheckpointResult &result) {
      duckdb_checkpoint_report out = {result.microseconds, result.failed ? 1 : 0, result.error.c_str()};
      target(context, &out);
    };
  };
  try
  {
    myduck::OnlineCompaction online;
    online.copy_rows_per_sec = copy_rows_per_sec;
    online.report = [compaction_report, context](const myduck::CompactionReport &result) {
      duckdb_compaction_report out = {result.phase, result.finished ? 1 : 0, result.failed ? 1 : 0,
                                      result.copy_us, result.swap_us, result.keys, result.rounds,
                                      result.error.c_str()};
      compaction_report(context, &out);
    };
    return new myduck::Checkpointer(
        std::string(mysql_real_data_home) + myduck::DUCKDB_FILE_NAME + ".wal", wal_bytes,
        forward(report), vacuum_every, forward(vacuum_report), std::string(swap_schema), min_dead_percent,
        max_table_rows, &online, max_interval_ms);
  }
  catch (...)
  {
    return nullptr;
  }
}

void CheckpointerStop(void *checkpointer)
{
  delete static_cast<myduck::Checkpointer *>(checkpointer);
}

int CheckpointerVacuumDue(void *checkpointer)
{
  return static_cast<myduck::Checkpointer *>(checkpointer)->VacuumDue() ? 1 : 0;
}

void CheckpointerRunVacuum(void *checkpointer)
{
  static_cast<myduck::Checkpointer *>(checkpointer)->RunVacuum();
}

int CopyError(const std::string &error, char *buffer, size_t capacity)
{
  if (buffer && capacity)
  {
    size_t length = std::min(error.size(), capacity - 1);
    std::memcpy(buffer, error.data(), length);
    buffer[length] = 0;
  }
  return 1;
}

void StageSetWorker(int active, unsigned worker, uint64_t base, uint64_t generation)
{
  myduck::CdcStage::SetWorker(active != 0, worker, base, generation);
}

void StageRequestMerge(uint64_t first, uint64_t last)
{
  myduck::CdcStage::RequestMerge(first, last);
}

int StageTakeMerge(uint64_t *first, uint64_t *last)
{
  return first && last && myduck::CdcStage::TakeMerge(*first, *last) ? 1 : 0;
}

int StageClear(uint64_t first, uint64_t last, char *error, size_t capacity)
{
  try
  {
    std::string message;
    return myduck::CdcStage::Clear(first, last, message) ? CopyError(message, error, capacity) : 0;
  }
  catch (const std::exception &e)
  {
    return CopyError(e.what(), error, capacity);
  }
}

static void FillStageReport(duckdb_cdc_stage_report *report)
{
  const auto &counters= myduck::cdc_stage_counters;
  report->flush_only_us= counters.flush_only_us.load(std::memory_order_relaxed);
  report->merge_us= counters.merge_us.load(std::memory_order_relaxed);
  report->last_flush_only_us= counters.last_flush_only_us.load(std::memory_order_relaxed);
  report->last_merge_us= counters.last_merge_us.load(std::memory_order_relaxed);
  report->stage_rows= counters.stage_rows.load(std::memory_order_relaxed);
  report->rows_deleted= counters.rows_deleted.load(std::memory_order_relaxed);
  report->rows_inserted= counters.rows_inserted.load(std::memory_order_relaxed);
  report->rows_deleted_unknown= counters.rows_deleted_unknown.load(std::memory_order_relaxed);
  report->flush_keys= counters.flush_keys.load(std::memory_order_relaxed);
  report->flush_keys_total= counters.flush_keys_total.load(std::memory_order_relaxed);
  report->flush_stage_rows= counters.flush_stage_rows.load(std::memory_order_relaxed);
  report->merge_rows_targets= counters.merge_rows_targets.load(std::memory_order_relaxed);
  report->merge_table_targets= counters.merge_table_targets.load(std::memory_order_relaxed);
  report->merge_parallel_runs= counters.merge_parallel_runs.load(std::memory_order_relaxed);
  report->merge_parallel_tables= counters.merge_parallel_tables.load(std::memory_order_relaxed);
  report->merge_cpu_us= counters.merge_cpu_us.load(std::memory_order_relaxed);
  report->last_merge_cpu_us= counters.last_merge_cpu_us.load(std::memory_order_relaxed);
  report->selection_us= counters.selection_us.load(std::memory_order_relaxed);
  report->keys_create_us= counters.keys_create_us.load(std::memory_order_relaxed);
  report->keys_shape_us= counters.keys_shape_us.load(std::memory_order_relaxed);
  report->keys_drop_us= counters.keys_drop_us.load(std::memory_order_relaxed);
  report->keys_fill_us= counters.keys_fill_us.load(std::memory_order_relaxed);
  report->materialize_us= counters.materialize_us.load(std::memory_order_relaxed);
  report->retention_materialize_us= counters.retention_materialize_us.load(std::memory_order_relaxed);
  report->delete_us= counters.delete_us.load(std::memory_order_relaxed);
  report->insert_us= counters.insert_us.load(std::memory_order_relaxed);
  report->stage_rows_in= counters.stage_rows_in.load(std::memory_order_relaxed);
  report->dedup_cross_hits= counters.dedup_cross_hits.load(std::memory_order_relaxed);
  report->stage_chunk_allocs= counters.stage_chunk_allocs.load(std::memory_order_relaxed);
  report->stage_chunk_rows= counters.stage_chunk_rows.load(std::memory_order_relaxed);
  report->key_table_reuse_runs= counters.key_table_reuse_runs.load(std::memory_order_relaxed);
  report->key_table_reuse_creates= counters.key_table_reuse_creates.load(std::memory_order_relaxed);
  report->keys_clear_us= counters.keys_clear_us.load(std::memory_order_relaxed);
  report->keys_release_us= counters.keys_release_us.load(std::memory_order_relaxed);
  report->key_table_releases= counters.key_table_releases.load(std::memory_order_relaxed);
  report->sort_keys_runs= counters.sort_keys_runs.load(std::memory_order_relaxed);
  report->sort_keys_us= counters.sort_keys_us.load(std::memory_order_relaxed);
  report->dedup_map_runs= counters.dedup_map_runs.load(std::memory_order_relaxed);
  report->key_arena_runs= counters.key_arena_runs.load(std::memory_order_relaxed);
  report->key_arena_bytes= counters.key_arena_bytes.load(std::memory_order_relaxed);
  report->int_key_runs= counters.int_key_runs.load(std::memory_order_relaxed);
  report->dedup_batch_runs= counters.dedup_batch_runs.load(std::memory_order_relaxed);
  report->dedup_batch_rows= counters.dedup_batch_rows.load(std::memory_order_relaxed);
  report->chunk_rows_runs= counters.chunk_rows_runs.load(std::memory_order_relaxed);
  report->stage_clear_batch_runs= counters.stage_clear_batch_runs.load(std::memory_order_relaxed);
  report->stage_clear_batch_tables= counters.stage_clear_batch_tables.load(std::memory_order_relaxed);
  report->stage_clear_calls= counters.stage_clear_calls.load(std::memory_order_relaxed);
  report->stage_clear_tables_seen= counters.stage_clear_tables_seen.load(std::memory_order_relaxed);
}

void StageReport(duckdb_cdc_stage_report *report, size_t size)
{
  if (!report)
    return;
  duckdb_cdc_stage_report full{};
  FillStageReport(&full);
  memcpy(report, &full, size < sizeof(full) ? size : sizeof(full));
}

int StageClearAll(char *error, size_t capacity)
{
  try
  {
    std::string message;
    return myduck::CdcStage::ClearAll(message) ? CopyError(message, error, capacity) : 0;
  }
  catch (const std::exception &e)
  {
    return CopyError(e.what(), error, capacity);
  }
}

void *NativeCreate()
{
  try
  {
    return new myduck::NativeBatch();
  }
  catch (...)
  {
    return nullptr;
  }
}

void NativeDestroy(void *batch)
{
  delete static_cast<myduck::NativeBatch *>(batch);
}

int NativeKnown(void *batch, const char *database, const char *table)
{
  return static_cast<myduck::NativeBatch *>(batch)->Known(database, table) ? 1 : 0;
}

int NativeDescribe(void *batch, const char *database, const char *table,
                   const duckdb_native_column *columns, size_t count)
{
  try
  {
    myduck::NativeTableMeta meta;
    meta.database = database;
    meta.table = table;
    for (size_t i = 0; i < count; ++i)
    {
      myduck::NativeColumn column;
      column.name = columns[i].name;
      column.charset = columns[i].charset;
      column.is_unsigned = columns[i].is_unsigned != 0;
      column.primary = columns[i].primary != 0;
      meta.columns.push_back(std::move(column));
    }
    static_cast<myduck::NativeBatch *>(batch)->Describe(std::move(meta));
    return 0;
  }
  catch (...)
  {
    return 1;
  }
}

void NativeForget(void *batch)
{
  static_cast<myduck::NativeBatch *>(batch)->Forget();
}

int NativePrepare(void *batch, const duckdb_cdc_effect *effects, size_t count, int checksum,
                  unsigned char *flags, size_t flag_count, char *reason, size_t capacity)
{
  try
  {
    std::string message;
    if (static_cast<myduck::NativeBatch *>(batch)->Prepare(effects, count, checksum != 0, flags, flag_count,
                                                           message))
      return 1;
    CopyError(message, reason, capacity);
    return 0;
  }
  catch (const std::exception &e)
  {
    CopyError(e.what(), reason, capacity);
    return -1;
  }
}

int NativeInject(void *batch, const duckdb_cdc_effect *effects, size_t first, size_t last,
                 const unsigned char *flags, unsigned worker, uint64_t base, uint64_t generation,
                 char *error, size_t capacity)
{
  try
  {
    static_cast<myduck::NativeBatch *>(batch)->Inject(effects, first, last, flags, worker, base, generation);
    return 0;
  }
  catch (const std::exception &e)
  {
    return CopyError(e.what(), error, capacity);
  }
}

int CompactAlone(const char *schema, const char *table, char *error, size_t capacity)
{
  if (!schema || !table)
  {
    CopyError("missing table name", error, capacity);
    return DUCKDB_API_ERROR;
  }
  try
  {
    std::string message;
    switch (myduck::CompactAlone(schema, table, message))
    {
    case myduck::CompactResult::DONE: return DUCKDB_API_OK;
    case myduck::CompactResult::SKIPPED: return DUCKDB_API_SKIPPED;
    default:
      CopyError(message, error, capacity);
      return DUCKDB_API_ERROR;
    }
  }
  catch (const std::exception &e)
  {
    CopyError(e.what(), error, capacity);
    return DUCKDB_API_ERROR;
  }
}

const duckdb_cdc_api_v1 *CdcApi(plugin_ref plugin)
{
  const auto *declaration = plugin_decl(plugin);
  return duckdb_cdc_api_get(declaration->version_info, PLUGIN_VERSION DUCKDB_PLUGIN_API_TAG,
                            declaration->info, MYSQL_DAEMON_INTERFACE_VERSION);
}
}

duckdb_engine_api_v1 duckdb_engine_api = {
    MYSQL_HANDLERTON_INTERFACE_VERSION, DUCKDB_PLUGIN_API_VERSION,
    sizeof(duckdb_engine_api_v1), Ready, CatalogSnapshot, CheckpointerStart, CheckpointerStop,
    CheckpointerVacuumDue, CheckpointerRunVacuum,
    StageSetWorker, StageRequestMerge, StageTakeMerge, StageClear, StageClearAll,
    NativeCreate, NativeDestroy, NativeKnown, NativeDescribe, NativeForget, NativePrepare,
    NativeInject, CompactAlone, CheckpointerStartOnline, StageReport};

int duckdb_plugin_api_init()
{
  closing.store(false);
  LEX_CSTRING name = {"DUCKDB_CDC", 10};
  auto plugin = plugin_lock_by_name(nullptr, &name, MYSQL_DAEMON_PLUGIN);
  if (!plugin) return 0;
  const bool compatible = CdcApi(plugin) != nullptr;
  plugin_unlock(nullptr, plugin);
  if (!compatible)
    sql_print_error("DuckDB: incompatible CDC plugin API; install matching engine and CDC packages");
  return compatible ? 0 : 1;
}

void duckdb_stop_cdc()
{
  closing.store(true);
  LEX_CSTRING name = {"DUCKDB_CDC", 10};
  auto plugin = plugin_lock_by_name(nullptr, &name, MYSQL_DAEMON_PLUGIN);
  if (!plugin) return;
  const auto *api = CdcApi(plugin);
  if (!api)
  {
    sql_print_error("DuckDB: refusing unsafe shutdown with incompatible CDC plugin API");
    plugin_unlock(nullptr, plugin);
    if (myduck::DuckdbManager::IsInitialized()) std::abort();
    return;
  }
  api->stop_and_join();
  plugin_unlock(nullptr, plugin);
}
