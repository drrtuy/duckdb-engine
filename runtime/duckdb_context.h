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

#include <time.h>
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

  flush_appenders() does two separate pieces of work: DeltaAppenders::flush_all() writes the rows
  the connection queued in appenders, and CdcStage::Merge() applies the staged rows once the
  plugin has requested a merge on that thread. Every statement that reads or deletes from a
  DuckDB table calls flush_appenders() first, so the merge runs in the first such statement after
  the request: for the CDC committer that is the DELETE of its checkpoint row, which the plugin
  times as part of its checkpoint section, not of its COMMIT. flush_only_us times flush_all() on a
  CDC stage worker, where it writes the fallback path's stage tables as part of the injection; it
  is summed over the workers, so it can exceed the elapsed time of the injection. The plugin
  cannot time either piece itself, so both are measured here and handed over as one block.

  The totals are cumulative and monotone, except the gauges, which are overwritten when the
  flush or merge they describe ends: last_flush_only_us, last_merge_us, last_merge_cpu_us,
  flush_keys and flush_stage_rows describe one flush, not the lifetime of the process. Every
  field is a separate relaxed atomic written by whichever thread did the work, so one read of
  the block is not a snapshot of a single flush.

  Cost: one steady_clock reading pair per flush_all and per Merge, two thread CPU clock readings
  and a row count read per merge statement, one atomic addition and one map update under a shared
  mutex per stage table registration, one counter increment per row the native path stages, up to
  eight steady_clock reading pairs per table and merge for the phase timers, and atomic additions
  per stage chunk and per stage table and inject for the staging figures.
*/
struct CdcStageCounters
{
  std::atomic<uint64_t> flush_only_us{0};  // DeltaAppenders::flush_all on CDC stage workers
  std::atomic<uint64_t> merge_us{0};       // CdcStage::Merge
  std::atomic<uint64_t> last_flush_only_us{0};   // one call of it (gauge)
  std::atomic<uint64_t> last_merge_us{0};        // one call of it (gauge)
  // Processor time of the thread that runs the merge, not elapsed. DuckDB runs parts of the merge
  // on its own threads, so a low share of elapsed time can mean parallel work as well as waiting.
  std::atomic<uint64_t> merge_cpu_us{0};
  std::atomic<uint64_t> last_merge_cpu_us{0};
  std::atomic<uint64_t> stage_rows{0};     // rows written into stage tables, both paths
  std::atomic<uint64_t> rows_deleted{0};   // target rows the merges deleted
  std::atomic<uint64_t> rows_inserted{0};  // target rows the merges inserted
  std::atomic<uint64_t> rows_deleted_unknown{0};  // table DELETEs whose result carried no count
  std::atomic<uint64_t> flush_keys_total{0};      // sum of flush_keys over every merge
  std::atomic<uint64_t> flush_keys{0};            // distinct keys of the last merge, statement path only (gauge)
  // Which merge path a flush takes, and whether the parallel dispatch ran.
  std::atomic<uint64_t> merge_rows_targets{0};
  std::atomic<uint64_t> merge_table_targets{0};
  std::atomic<uint64_t> merge_parallel_runs{0};
  std::atomic<uint64_t> merge_parallel_tables{0};
  std::atomic<uint64_t> flush_stage_rows{0};      // stage rows the last merge consumed (gauge)
  std::atomic<uint64_t> selection_us{0};
  std::atomic<uint64_t> keys_create_us{0};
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
  std::atomic<uint64_t> key_arena_runs{0};
  std::atomic<uint64_t> key_arena_bytes{0};
  std::atomic<uint64_t> dedup_batch_runs{0};
  std::atomic<uint64_t> dedup_batch_rows{0};
  std::atomic<uint64_t> chunk_rows_runs{0};
  // Rows staged for each merge generation. A merge consumes the generations it was asked for and
  // forgets them here; merges, registrations and stage clears touch the map.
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

inline bool ThreadCpuUs(uint64_t &us)
{
  struct timespec now;
  if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &now) != 0)
    return false;
  us= static_cast<uint64_t>(now.tv_sec) * 1000000u + static_cast<uint64_t>(now.tv_nsec) / 1000u;
  return true;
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
      const auto started= std::chrono::steady_clock::now();
      const bool failed= m_appenders->flush_all(false, error_msg);
      const uint64_t elapsed= ElapsedUs(started);
      if (CdcStage::Active())
      {
        cdc_stage_counters.flush_only_us.fetch_add(elapsed, std::memory_order_relaxed);
        cdc_stage_counters.last_flush_only_us.store(elapsed, std::memory_order_relaxed);
      }
      if (failed)
        return true;
    }
    uint64_t stage_first= 0, stage_last= 0;
    if (CdcStage::TakeMerge(stage_first, stage_last))
    {
      uint64_t cpu_before= 0;
      const bool cpu_known= ThreadCpuUs(cpu_before);
      const auto started= std::chrono::steady_clock::now();
      const bool failed= CdcStage::Merge(*m_con, stage_first, stage_last, error_msg);
      const uint64_t elapsed= ElapsedUs(started);
      cdc_stage_counters.merge_us.fetch_add(elapsed, std::memory_order_relaxed);
      cdc_stage_counters.last_merge_us.store(elapsed, std::memory_order_relaxed);
      uint64_t cpu_after= 0;
      if (cpu_known && ThreadCpuUs(cpu_after))
      {
        const uint64_t cpu_used= cpu_after > cpu_before ? cpu_after - cpu_before : 0;
        cdc_stage_counters.merge_cpu_us.fetch_add(cpu_used, std::memory_order_relaxed);
        cdc_stage_counters.last_merge_cpu_us.store(cpu_used, std::memory_order_relaxed);
      }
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
