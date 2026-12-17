/*
  Copyright (c) 2026, MariaDB Foundation.
  Copyright (c) 2026, Roman Nozdrin <drrtuy@gmail.com>
  Copyright (c) 2026, Leonid Fedorov.

  This program is free software; you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation; version 2 of the License.

  This program is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
  GNU General Public License for more details.

  You should have received a copy of the GNU General Public License
  along with this program; if not, write to the Free Software
  Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1335 USA
*/

#pragma once

#include <sys/resource.h>
#include "dt_stage.h"
#include "duckdb_manager.h"
#include "duckdb_query.h"
#include "delta_appender.h"

#include <my_global.h>
#include <my_bitmap.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <map>
#include <mutex>

class THD;
struct TABLE;

namespace myduck
{

/*
  What the engine knows about the CDC stage path and the plugin cannot see.

  A COMMIT that the CDC plugin hands to the engine runs flush_appenders() inside it, and that
  function does two separate pieces of work: DeltaAppenders::flush_all() writes the batches the
  engine queued itself, and CdcStage::Merge() applies the staged rows. The plugin issues one
  COMMIT and cannot tell the two apart, so the split is measured here, where both calls are made,
  and handed over as one block.

  The totals are cumulative and monotone, except the gauges of the last merge, which are
  overwritten when that merge ends: flush_keys and flush_stage_rows describe one flush, not the
  lifetime of the process. Every field is written by whichever thread did the work and read
  through the plugin's status lock with a single call, so a reader never pairs a figure from
  before a flush with one from after it.

  Cost: one steady_clock reading pair per flush_all and per Merge, one atomic addition per stage
  row and one map update per stage table, and nothing else on the row path.
*/
struct CdcStageCounters
{
  std::atomic<uint64_t> flush_only_us{0};  // DeltaAppenders::flush_all, all connections
  std::atomic<uint64_t> merge_us{0};       // CdcStage::Merge, all connections
  std::atomic<uint64_t> last_flush_only_us{0};   // one call of it (gauge)
  std::atomic<uint64_t> last_merge_us{0};        // one call of it (gauge)
  // Processor time, not elapsed: the merge is the largest thing the committer thread does, and the
  // gap between the two says whether it is computing or waiting for something else.
  std::atomic<uint64_t> merge_cpu_us{0};
  std::atomic<uint64_t> last_merge_cpu_us{0};
  std::atomic<uint64_t> stage_rows{0};     // rows written into stage tables, both paths
  std::atomic<uint64_t> rows_deleted{0};   // target rows the merges deleted
  std::atomic<uint64_t> rows_inserted{0};  // target rows the merges inserted
  std::atomic<uint64_t> rows_deleted_unknown{0};  // merges whose DELETE count was not available
  std::atomic<uint64_t> flush_keys_total{0};      // sum of the distinct keys of every merge
  std::atomic<uint64_t> flush_keys{0};            // distinct keys of the last merge (gauge)
  // Which merge path a flush takes, and whether the parallel dispatch ran. Two rounds were lost
  // to guessing this; a counter answers it in one drain.
  std::atomic<uint64_t> merge_rows_targets{0};
  std::atomic<uint64_t> merge_table_targets{0};
  std::atomic<uint64_t> merge_parallel_runs{0};
  std::atomic<uint64_t> merge_parallel_tables{0};
  std::atomic<uint64_t> flush_stage_rows{0};      // stage rows the last merge consumed (gauge)
  std::atomic<uint64_t> selection_us{0};
  std::atomic<uint64_t> keys_create_us{0};
  std::atomic<uint64_t> keys_shape_us{0};
  std::atomic<uint64_t> keys_drop_us{0};
  std::atomic<uint64_t> keys_fill_us{0};
  std::atomic<uint64_t> materialize_us{0};
  std::atomic<uint64_t> retention_materialize_us{0};
  std::atomic<uint64_t> delete_us{0};
  std::atomic<uint64_t> insert_us{0};
  std::atomic<uint64_t> stage_rows_in{0};
  std::atomic<uint64_t> dedup_cross_hits{0};
  std::atomic<uint64_t> stage_chunk_allocs{0};
  std::atomic<uint64_t> stage_chunk_rows{0};
  std::atomic<uint64_t> key_table_reuse_runs{0};
  std::atomic<uint64_t> key_table_reuse_creates{0};
  std::atomic<uint64_t> keys_clear_us{0};
  std::atomic<uint64_t> keys_release_us{0};
  std::atomic<uint64_t> key_table_releases{0};
  std::atomic<uint64_t> sort_keys_runs{0};
  std::atomic<uint64_t> sort_keys_us{0};
  std::atomic<uint64_t> dedup_map_runs{0};
  std::atomic<uint64_t> key_arena_runs{0};
  std::atomic<uint64_t> key_arena_bytes{0};
  std::atomic<uint64_t> int_key_runs{0};
  std::atomic<uint64_t> dedup_batch_runs{0};
  std::atomic<uint64_t> dedup_batch_rows{0};
  std::atomic<uint64_t> chunk_rows_runs{0};
  std::atomic<uint64_t> stage_clear_batch_runs{0};
  std::atomic<uint64_t> stage_clear_batch_tables{0};
  std::atomic<uint64_t> stage_clear_calls{0};
  std::atomic<uint64_t> stage_clear_tables_seen{0};
  // Rows staged for each merge generation. A merge consumes the generations it was asked for and
  // forgets them here; only a merge and one registration per stage table touch the map.
  std::mutex stage_rows_mutex;
  std::map<uint64_t, uint64_t> stage_rows_by_generation;

  void StageRows(uint64_t generation, uint64_t rows)
  {
    if (!rows)
      return;
    stage_rows.fetch_add(rows, std::memory_order_relaxed);
    std::lock_guard<std::mutex> guard(stage_rows_mutex);
    stage_rows_by_generation[generation]+= rows;
  }
  // Rows staged for generations [first, last], removed from the map: what the merge about to run
  // will consume, not what a later generation has staged meanwhile.
  uint64_t TakeStageRows(uint64_t first, uint64_t last)
  {
    uint64_t rows= 0;
    std::lock_guard<std::mutex> guard(stage_rows_mutex);
    for (auto found= stage_rows_by_generation.lower_bound(first);
         found != stage_rows_by_generation.end() && found->first <= last;)
    {
      rows+= found->second;
      found= stage_rows_by_generation.erase(found);
    }
    return rows;
  }
};

inline CdcStageCounters cdc_stage_counters;

inline uint64_t ThreadCpuUs()
{
  struct rusage usage;
  if (getrusage(RUSAGE_THREAD, &usage) != 0)
    return 0;
  return static_cast<uint64_t>(usage.ru_utime.tv_sec) * 1000000u +
         static_cast<uint64_t>(usage.ru_utime.tv_usec) +
         static_cast<uint64_t>(usage.ru_stime.tv_sec) * 1000000u +
         static_cast<uint64_t>(usage.ru_stime.tv_usec);
}

inline uint64_t ElapsedUs(std::chrono::steady_clock::time_point since)
{
  return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
      std::chrono::steady_clock::now() - since).count());
}

enum class BatchState
{
  UNDEFINED= 0,
  NOT_IN_BATCH,
  IN_INSERT_ONLY_BATCH,
  IN_MIX_BATCH
};

class DuckdbThdContext
{
public:
  DuckdbThdContext() : batch_state(BatchState::UNDEFINED)
  {
    m_con= DuckdbManager::CreateConnection();
  }

  ~DuckdbThdContext()
  {
    std::string error_msg;
    duckdb_trans_rollback(error_msg);
  }

  bool has_transaction() { return m_con && m_con->HasActiveTransaction(); }

  bool duckdb_trans_begin(std::string &error_msg)
  {
    if (!m_con)
    {
      error_msg= "DuckDB connection is not available";
      return true;
    }
    if (m_con->HasActiveTransaction())
      return false;

    auto result= duckdb_query(*m_con, "BEGIN");
    if (result->HasError())
    {
      error_msg= result->GetError();
      return true;
    }
    return false;
  }

  bool duckdb_trans_commit(std::string &error_msg)
  {
    if (!m_con)
      return true;

    if (m_con->HasActiveTransaction())
    {
      auto result= duckdb_query(*m_con, "COMMIT");
      if (result->HasError())
      {
        error_msg= result->GetError().c_str();
        return true;
      }
    }
    set_batch_state(BatchState::UNDEFINED);
    return false;
  }

  bool duckdb_trans_rollback(std::string &error_msg)
  {
    if (m_appenders)
    {
      m_appenders->discard_all();
      m_appenders.reset();
    }

    if (!m_con)
      return true;

    if (m_con->HasActiveTransaction())
    {
      auto result= duckdb_query(*m_con, "ROLLBACK");
      if (result->HasError())
      {
        error_msg= result->GetError().c_str();
        return true;
      }
    }
    set_batch_state(BatchState::UNDEFINED);
    return false;
  }

  duckdb::Connection &get_connection() { return *m_con; }

  /** Set DuckDB current schema (CREATE SCHEMA IF NOT EXISTS + USE). */
  void config_duckdb_env(const std::string &schema);

  /** Set DuckDB's TimeZone from the THD's time_zone. */
  void config_duckdb_timezone(THD *thd);

  /** Configure DuckDB session variables (timezone, optimizer flags) from THD.
   */
  void config_duckdb_session(THD *thd);

  void delete_appender(const std::string &schema, const std::string &table)
  {
    if (!m_appenders || m_appenders->is_empty())
      return;
    std::string db= schema, tb= table;
    m_appenders->delete_appender(db, tb);
  }

  bool flush_appenders(std::string &error_msg)
  {
    if (m_appenders && !m_appenders->is_empty())
    {
      // The two halves are timed apart: a reader can subtract them from the plugin's COMMIT only
      // when it knows which part of that COMMIT each one is.
      const auto started= std::chrono::steady_clock::now();
      const bool failed= m_appenders->flush_all(false, error_msg);
      const uint64_t elapsed= ElapsedUs(started);
      cdc_stage_counters.flush_only_us.fetch_add(elapsed, std::memory_order_relaxed);
      cdc_stage_counters.last_flush_only_us.store(elapsed, std::memory_order_relaxed);
      if (failed)
        return true;
    }
    uint64_t stage_first= 0, stage_last= 0;
    if (CdcStage::TakeMerge(stage_first, stage_last))
    {
      const uint64_t cpu_before= ThreadCpuUs();
      const auto started= std::chrono::steady_clock::now();
      const bool failed= CdcStage::Merge(*m_con, stage_first, stage_last, error_msg);
      const uint64_t elapsed= ElapsedUs(started);
      cdc_stage_counters.merge_us.fetch_add(elapsed, std::memory_order_relaxed);
      cdc_stage_counters.last_merge_us.store(elapsed, std::memory_order_relaxed);
      const uint64_t cpu_used= ThreadCpuUs() - cpu_before;
      cdc_stage_counters.merge_cpu_us.fetch_add(cpu_used, std::memory_order_relaxed);
      cdc_stage_counters.last_merge_cpu_us.store(cpu_used, std::memory_order_relaxed);
      if (failed)
        return true;
    }
    set_batch_state(BatchState::UNDEFINED);
    return false;
  }

  DeltaAppender *get_appender(TABLE *table);

  int append_row_insert(TABLE *table, const MY_BITMAP *blob_map);

  int append_row_update(TABLE *table, const uchar *old_row);

  int append_row_delete(TABLE *table);

  void set_in_copy_ddl(bool in) { in_copy_ddl= in; }
  bool is_in_copy_ddl() const { return in_copy_ddl; }

  void set_batch_state(BatchState state) { batch_state= state; }
  BatchState get_batch_state() { return batch_state; }

  /*
    KILL QUERY / max_statement_time reach DuckDB only between
    begin_interruptible() and end_interruptible(), i.e. while a pushed-down
    SELECT or a function wrapper's statement runs. COMMIT and appender
    flushes never see an interrupt. `con` is the connection running the
    statement, by default the THD's own.
  */
  void begin_interruptible(duckdb::Connection *con= nullptr);
  void end_interruptible();
  /*
    DuckDB drops a pending interrupt when a query starts, so a kill that
    arrived before that is re-delivered here once the query is submitted.
  */
  void interrupt_if_killed(THD *thd);
  /** Called by the killing thread with thd->LOCK_thd_data held. */
  void interrupt();

private:
  std::shared_ptr<duckdb::Connection> m_con;
  std::mutex m_interrupt_mutex;
  /** The connection a kill interrupts; null outside the window */
  duckdb::Connection *m_interruptible= nullptr;
  bool in_copy_ddl= false;
  BatchState batch_state;
  std::unique_ptr<DeltaAppenders> m_appenders;

  /* Cached session variable values — propagated to DuckDB on change */
  ulonglong m_merge_join_threshold= 4611686018427387904ULL;
  ulonglong m_disabled_optimizers= 0;
  std::string m_explain_output_str;
  std::string m_current_schema;
  std::string m_current_timezone; /* zone DuckDB currently has */
  std::string m_unknown_timezone; /* last zone DuckDB rejected */
  int m_repeated_later= -1;       /* value of MARIADB_TZ_REPEATED_LATER_VAR */
  std::string m_system_timezone;  /* value of MARIADB_SYSTEM_TZ_VAR */
  bool m_tz_rules_set= false;     /* MARIADB_TZ_RULES_VAR is set */
  std::string m_collation;
};

/** Return the THD's DuckDB context, creating it on first use. */
DuckdbThdContext *get_thd_context(THD *thd);

/** Return true (and push ER_XAER_RMFAIL) when THD is inside an XA
    transaction.  DuckDB does not support XA. */
bool reject_xa_if_active(THD *thd);

/** Return true when THD is a replication applier thread. */
bool thd_is_replication_applier(THD *thd);

/** Return true when THD applies row events (replication or BINLOG). */
bool thd_is_row_injection(THD *thd);
bool thd_is_binlog_row_injection(THD *thd);

} // namespace myduck
