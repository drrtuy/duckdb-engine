#ifndef DUCKDB_PLUGIN_API_H
#define DUCKDB_PLUGIN_API_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define DUCKDB_PLUGIN_API_VERSION 10U
#define DUCKDB_PLUGIN_API_TAG ";duckdb-api=10"

#ifdef __cplusplus
extern "C" {
#endif

enum duckdb_api_result
{
  DUCKDB_API_OK = 0,
  DUCKDB_API_BUFFER_TOO_SMALL = 1,
  DUCKDB_API_NOT_READY = 2,
  DUCKDB_API_ERROR = 3,
  DUCKDB_API_SKIPPED = 4
};

struct duckdb_checkpoint_report
{
  uint64_t microseconds;
  int failed;
  const char *error;
};

typedef void (*duckdb_checkpoint_report_fn)(void *, const struct duckdb_checkpoint_report *);

struct duckdb_compaction_report
{
  int phase;
  int finished;
  int failed;
  uint64_t copy_us;
  uint64_t swap_us;
  uint64_t keys;
  uint64_t rounds;
  const char *error;
};

typedef void (*duckdb_compaction_report_fn)(void *, const struct duckdb_compaction_report *);

struct duckdb_cdc_effect
{
  const char *const *statements;
  const size_t *lengths;
  size_t count;
};

struct duckdb_native_column
{
  const char *name;
  const char *charset;
  int is_unsigned;
  int primary;
};

struct duckdb_dt_stage_report
{
  uint64_t flush_only_us;
  uint64_t merge_us;
  uint64_t last_flush_only_us;
  uint64_t last_merge_us;
  uint64_t stage_rows;
  uint64_t rows_deleted;
  uint64_t rows_inserted;
  uint64_t rows_deleted_unknown;
  uint64_t flush_keys;
  uint64_t flush_keys_total;
  uint64_t flush_stage_rows;
  uint64_t merge_rows_targets;
  uint64_t merge_table_targets;
  uint64_t merge_cpu_us;
  uint64_t last_merge_cpu_us;
  uint64_t selection_us;
  uint64_t keys_create_us;
  uint64_t keys_drop_us;
  uint64_t keys_fill_us;
  uint64_t materialize_us;
  uint64_t retention_materialize_us;
  uint64_t delete_us;
  uint64_t insert_us;
  uint64_t stage_rows_in;
  uint64_t dedup_cross_hits;
  uint64_t stage_chunk_allocs;
  uint64_t stage_chunk_rows;
  uint64_t stage_rows_folded;
};

struct duckdb_engine_api_v1
{
  int interface_version;
  uint32_t abi_version;
  uint32_t struct_size;
  int (*is_ready)(void);
  int (*catalog_snapshot)(const char *, const char *, uint32_t, char *, size_t, size_t *);
  void *(*checkpointer_start)(uint64_t, duckdb_checkpoint_report_fn, uint32_t,
                              duckdb_checkpoint_report_fn, const char *, uint32_t, uint64_t, uint64_t, void *);
  void (*checkpointer_stop)(void *);
  int (*checkpointer_vacuum_due)(void *);
  void (*checkpointer_run_vacuum)(void *);
  void (*stage_set_worker)(int, unsigned, uint64_t, uint64_t);
  void (*stage_request_merge)(uint64_t, uint64_t);
  int (*stage_take_merge)(uint64_t *, uint64_t *);
  int (*stage_clear)(uint64_t, uint64_t, char *, size_t);
  int (*stage_clear_all)(char *, size_t);
  void *(*native_create)(void);
  void (*native_destroy)(void *);
  int (*native_known)(void *, const char *, const char *);
  int (*native_describe)(void *, const char *, const char *, const struct duckdb_native_column *, size_t);
  void (*native_forget)(void *);
  int (*native_prepare)(void *, const struct duckdb_cdc_effect *, size_t, int, unsigned char *, size_t,
                        char *, size_t);
  int (*native_inject)(void *, const struct duckdb_cdc_effect *, size_t, size_t, const unsigned char *,
                       unsigned, uint64_t, uint64_t, char *, size_t);
  int (*compact_alone)(const char *, const char *, char *, size_t);
  void *(*checkpointer_start_online)(uint64_t, duckdb_checkpoint_report_fn, uint32_t,
                                     duckdb_checkpoint_report_fn, const char *, uint32_t, uint64_t,
                                     uint64_t, duckdb_compaction_report_fn, uint64_t, void *);
  void (*stage_report)(struct duckdb_dt_stage_report *, size_t);
};

struct duckdb_cdc_api_v1
{
  int interface_version;
  uint32_t abi_version;
  uint32_t struct_size;
  void (*stop_and_join)(void);
};

static inline const struct duckdb_engine_api_v1 *duckdb_engine_api_get(
    const char *actual_version, const char *expected_version, const void *info, int native_version)
{
  const struct duckdb_engine_api_v1 *api;
  if (!actual_version || !expected_version || strcmp(actual_version, expected_version) || !info)
    return NULL;
  api = (const struct duckdb_engine_api_v1 *)info;
  if (api->interface_version != native_version || api->abi_version != DUCKDB_PLUGIN_API_VERSION ||
      api->struct_size < sizeof(*api) || !api->is_ready || !api->catalog_snapshot)
    return NULL;
  return api;
}

static inline const struct duckdb_cdc_api_v1 *duckdb_cdc_api_get(
    const char *actual_version, const char *expected_version, const void *info, int native_version)
{
  const struct duckdb_cdc_api_v1 *api;
  if (!actual_version || !expected_version || strcmp(actual_version, expected_version) || !info)
    return NULL;
  api = (const struct duckdb_cdc_api_v1 *)info;
  if (api->interface_version != native_version || api->abi_version != DUCKDB_PLUGIN_API_VERSION ||
      api->struct_size < sizeof(*api) || !api->stop_and_join)
    return NULL;
  return api;
}

#ifdef __cplusplus
}
#endif

#endif
