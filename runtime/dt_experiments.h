#pragma once

#include <my_global.h>
#include <cstdint>

namespace myduck
{

extern my_bool cdc_exp_key_table_reuse_setting;
extern my_bool cdc_exp_sort_keys_setting;
extern my_bool cdc_exp_key_arena_setting;
extern my_bool cdc_exp_int_key_setting;
extern my_bool cdc_exp_dedup_batch_setting;
extern my_bool cdc_exp_dedup_map_setting;
extern ulonglong cdc_exp_chunk_rows_setting;
extern my_bool cdc_exp_stage_clear_batch_setting;
extern ulonglong cdc_exp_key_table_reuse_limit_setting;

bool CdcExpKeyTableReuse();
bool CdcExpSortKeys();
bool CdcExpKeyArena();
bool CdcExpIntKey();
bool CdcExpDedupBatch();
bool CdcExpDedupMap();
uint64_t CdcExpChunkRows();
bool CdcExpStageClearBatch();
uint64_t CdcExpKeyTableReuseLimit();

}
