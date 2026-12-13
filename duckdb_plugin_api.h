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

/*
  Cumulative figures of the CDC stage path. A COMMIT the CDC plugin issues runs both halves of the
  stage work inside the engine, so the plugin cannot time or count them itself; it reads this block
  with one call, under its own status lock, and publishes the fields as its counters.

  Every field is monotone except the two gauges of the last merge, which are overwritten when that
  merge finishes. Rows are counted where the engine writes or deletes them: the native inject and
  the stage tables of the fallback path both end up here.
*/
struct duckdb_cdc_stage_report
{
  uint64_t flush_only_us;     /* DeltaAppenders::flush_all, all connections */
  uint64_t merge_us;          /* CdcStage::Merge, all connections */
  uint64_t last_flush_only_us; /* the same for the last call only (gauge) */
  uint64_t last_merge_us;      /* the same for the last call only (gauge) */
  uint64_t stage_rows;        /* rows written into stage tables, both paths */
  uint64_t rows_deleted;      /* target rows the merges deleted */
  uint64_t rows_inserted;     /* target rows the merges inserted */
  uint64_t rows_deleted_unknown; /* merges whose DELETE reported no row count */
  uint64_t flush_keys;        /* distinct keys of the last merge (gauge) */
  uint64_t flush_keys_total;  /* sum of the distinct keys of every merge */
  uint64_t flush_stage_rows;  /* stage rows the last merge consumed (gauge) */
  uint64_t merge_rows_targets;   /* tables merged through the statement path */
  uint64_t merge_table_targets;  /* tables merged through materialised stage tables */
  uint64_t merge_parallel_runs;  /* flushes whose tables were spread over connections */
  uint64_t merge_parallel_tables;/* tables that went through that dispatch */
  uint64_t merge_cpu_us;         /* processor time of the merge calls */
  uint64_t last_merge_cpu_us;    /* the same for the last call (gauge) */
  uint64_t selection_us;         /* winner selection over the staged rows */
  uint64_t keys_create_us;       /* CREATE TABLE of the key table of one merge */
  uint64_t keys_shape_us;        /* DESCRIBE of the key projection of the target */
  uint64_t keys_drop_us;         /* DROP TABLE of the key table of one merge */
  uint64_t keys_fill_us;         /* appending the deleted keys into it */
  uint64_t materialize_us;       /* materialising in-memory stage rows */
  uint64_t retention_materialize_us; /* materialising rows for the retention copy */
  uint64_t delete_us;            /* the DELETE statements of the merges */
  uint64_t insert_us;            /* the inserts of the winners */
  uint64_t stage_rows_in;        /* rows the winner selection considered */
  uint64_t dedup_cross_hits;     /* staged rows that repeated a key of an earlier row */
  uint64_t stage_chunk_allocs;   /* chunk allocations on the native staging path */
  uint64_t stage_chunk_rows;     /* rows those chunks held */
  uint64_t key_table_reuse_runs;    /* merges that reused a cached key table */
  uint64_t key_table_reuse_creates; /* cached key tables the merges had to create */
  uint64_t keys_clear_us;           /* clearing a reused key table before appending */
  uint64_t keys_release_us;         /* clearing a reused key table after the merge */
  uint64_t key_table_releases;      /* merges that released a reused key table */
  uint64_t sort_keys_runs;          /* merges whose deleted keys were appended in key order */
  uint64_t sort_keys_us;            /* time spent ordering the deleted keys */
  uint64_t dedup_map_runs;          /* merges whose winner map was reserved and reused */
  uint64_t key_arena_runs;          /* stage tables whose keys went into an arena */
  uint64_t key_arena_bytes;         /* bytes those arenas held */
  uint64_t int_key_runs;            /* stage tables whose single integer key skipped the generic encoding */
  uint64_t dedup_batch_runs;        /* stage tables whose rows were collapsed against earlier rows of the batch */
  uint64_t dedup_batch_rows;        /* rows that were folded into an earlier row instead of stored */
  uint64_t chunk_rows_runs;         /* stage chunks that started from the configured row capacity */
  uint64_t stage_clear_batch_runs;  /* flushes whose stage tables were dropped in one statement */
  uint64_t stage_clear_batch_tables; /* tables dropped by those statements */
  uint64_t stage_clear_calls;        /* calls that had stage tables to drop */
  uint64_t stage_clear_tables_seen;  /* tables those calls named */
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
  /*
    Last field on purpose: an engine that does not implement it leaves the pointer NULL, and the
    plugin then publishes none of the stage counters instead of failing to load. The plugin zeroes
    the block before the call, so a field the engine does not know stays zero.
  */
  void (*stage_report)(struct duckdb_cdc_stage_report *, size_t);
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
