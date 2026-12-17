#include <my_global.h>
#include "dt_experiments.h"

namespace myduck
{

my_bool cdc_exp_key_table_reuse_setting= FALSE;
my_bool cdc_exp_sort_keys_setting= FALSE;
my_bool cdc_exp_key_arena_setting= FALSE;
my_bool cdc_exp_int_key_setting= FALSE;
my_bool cdc_exp_dedup_batch_setting= FALSE;
my_bool cdc_exp_dedup_map_setting= FALSE;
ulonglong cdc_exp_chunk_rows_setting= 0;
my_bool cdc_exp_stage_clear_batch_setting= FALSE;
ulonglong cdc_exp_key_table_reuse_limit_setting= 32;

bool CdcExpKeyTableReuse() { return cdc_exp_key_table_reuse_setting != FALSE; }
bool CdcExpSortKeys() { return cdc_exp_sort_keys_setting != FALSE; }
bool CdcExpKeyArena() { return cdc_exp_key_arena_setting != FALSE; }
bool CdcExpIntKey() { return cdc_exp_int_key_setting != FALSE; }
bool CdcExpDedupBatch() { return cdc_exp_dedup_batch_setting != FALSE; }
bool CdcExpDedupMap() { return cdc_exp_dedup_map_setting != FALSE; }
uint64_t CdcExpChunkRows() { return cdc_exp_chunk_rows_setting; }
bool CdcExpStageClearBatch() { return cdc_exp_stage_clear_batch_setting != FALSE; }
uint64_t CdcExpKeyTableReuseLimit() { return cdc_exp_key_table_reuse_limit_setting; }

}
