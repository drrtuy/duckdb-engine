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
#include <set>
#include <string>

class THD;
struct TABLE;

namespace myduck
{

struct DtStageCounters
{
  std::atomic<uint64_t> flush_only_us{0};
  std::atomic<uint64_t> merge_us{0};
  std::atomic<uint64_t> last_flush_only_us{0};
  std::atomic<uint64_t> last_merge_us{0};
  std::atomic<uint64_t> merge_cpu_us{0};
  std::atomic<uint64_t> last_merge_cpu_us{0};
  std::atomic<uint64_t> stage_rows{0};
  std::atomic<uint64_t> rows_deleted{0};
  std::atomic<uint64_t> rows_inserted{0};
  std::atomic<uint64_t> rows_deleted_unknown{0};
  std::atomic<uint64_t> flush_keys_total{0};
  std::atomic<uint64_t> flush_keys{0};
  std::atomic<uint64_t> merge_rows_targets{0};
  std::atomic<uint64_t> merge_table_targets{0};
  std::atomic<uint64_t> flush_stage_rows{0};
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
  std::atomic<uint64_t> stage_rows_folded{0};
  std::mutex stage_rows_mutex;
  std::map<uint64_t, uint64_t> stage_rows_by_generation;

  void StageRows(uint64_t generation, uint64_t rows)
  {
    if (!rows)
      return;
    std::lock_guard<std::mutex> guard(stage_rows_mutex);
    stage_rows_by_generation[generation]+= rows;
  }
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

inline DtStageCounters dt_stage_counters;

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

void set_table_comment(duckdb::Connection &connection, const std::string &db,
                       const std::string &table, const std::string &comment);

class DuckdbThdContext
{
public:
  DuckdbThdContext() : batch_state(BatchState::UNDEFINED)
  {
    m_con= DuckdbManager::CreateConnection();
  }

  ~DuckdbThdContext()
  {
    try
    {
      std::string error_msg;
      duckdb_trans_rollback(error_msg);
    }
    catch (...)
    {
    }
  }

  bool has_connection() const { return m_con != nullptr; }

  bool has_transaction()
  {
    try
    {
      return m_con && m_con->HasActiveTransaction();
    }
    catch (...)
    {
      return false;
    }
  }

  bool duckdb_trans_begin(std::string &error_msg)
  {
    if (!m_con)
    {
      error_msg= "DuckDB connection is not available";
      return true;
    }
    try
    {
      if (m_con->HasActiveTransaction())
        return false;

      m_writes++;
      auto result= duckdb_query(*m_con, "BEGIN");
      if (result->HasError())
      {
        error_msg= result->GetError();
        return true;
      }
      return false;
    }
    catch (const std::exception &e)
    {
      error_msg= e.what();
      return true;
    }
    catch (...)
    {
      error_msg= "unknown exception";
      return true;
    }
  }

  /**
    DuckDB turns the COMMIT of a transaction that an earlier error (e.g. a
    write conflict or constraint violation) invalidated into a silent ROLLBACK.
    Check the active MetaTransaction's validity flag directly so the caller can
    fail the commit, or its prepare, without running a probe query.

    @return true if the transaction is invalidated
  */
  bool duckdb_trans_invalidated() const;

  bool duckdb_trans_commit(std::string &error_msg)
  {
    if (!m_con)
    {
      error_msg= "DuckDB connection is not available";
      return true;
    }

    try
    {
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
      m_fk_tables.clear();
      m_moved_sequences.clear();
      m_seen_loads.clear();
      m_earlier_changes= false;
      end_statement(false);
      return false;
    }
    catch (const std::exception &e)
    {
      error_msg= e.what();
      return true;
    }
    catch (...)
    {
      error_msg= "unknown exception";
      return true;
    }
  }

  bool duckdb_trans_rollback(std::string &error_msg)
  {
    m_writes++;
    try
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
      m_fk_tables.clear();
      m_moved_sequences.clear();
      m_seen_loads.clear();
      m_earlier_changes= false;
      end_statement(false);
      return false;
    }
    catch (const std::exception &e)
    {
      error_msg= e.what();
      return true;
    }
    catch (...)
    {
      error_msg= "unknown exception";
      return true;
    }
  }

  /**
    Whether a table takes part in a FOREIGN KEY, as child or parent, as
    looked up in this transaction. Cached until the transaction ends or a
    DDL of this thread, which can change it. Another session cannot change
    the answer for a child meanwhile (it holds the child's MDL), but may
    create a child of a parent: the parent is then not recognised as one
    until the next transaction, and its rows stay buffered meanwhile.
    Key: "db.table", lower case.
  */
  std::map<std::string, bool> &fk_tables() { return m_fk_tables; }

  std::set<std::string> &moved_sequences() { return m_moved_sequences; }

  std::set<std::pair<const void *, uint64_t>> &seen_loads() { return m_seen_loads; }

  duckdb::Connection &get_connection() { return *m_con; }

  /** Set DuckDB current schema, "main" if the database has none in DuckDB. */
  void config_duckdb_env(const std::string &schema);

  /** Set DuckDB's TimeZone from the THD's time_zone. */
  void config_duckdb_timezone(THD *thd);

  /** Configure DuckDB session variables (timezone, optimizer flags) from THD.
   */
  void config_duckdb_session(THD *thd);

  void record_select_pushdown_rejection(THD *thd, const char *reason);
  void warn_select_fallback(THD *thd);

  void delete_appender(const std::string &schema, const std::string &table)
  {
    if (!m_appenders || m_appenders->is_empty())
      return;
    std::string db= schema, tb= table;
    m_appenders->delete_appender(db, tb);
  }

  bool flush_appenders(std::string &error_msg)
  {
    m_writes++;
    if (!m_con)
    {
      error_msg= "DuckDB connection is not available";
      return true;
    }
    try
    {
      if (has_buffered_rows())
      {
        m_statement_wrote|=
            m_statement_started && m_appenders->has_statement_rows();
        const auto started= std::chrono::steady_clock::now();
        const bool failed= m_appenders->flush_all(false, error_msg);
        const uint64_t elapsed= ElapsedUs(started);
        if (CdcStage::Active())
        {
          dt_stage_counters.flush_only_us.fetch_add(elapsed, std::memory_order_relaxed);
          dt_stage_counters.last_flush_only_us.store(elapsed, std::memory_order_relaxed);
        }
        if (failed)
        {
          lose_transaction("the batch could not be written");
          return true;
        }
      }
      uint64_t stage_first= 0, stage_last= 0;
      if (CdcStage::TakeMerge(stage_first, stage_last))
      {
        uint64_t cpu_before= 0;
        const bool cpu_known= ThreadCpuUs(cpu_before);
        const auto started= std::chrono::steady_clock::now();
        const bool failed= CdcStage::Merge(*m_con, stage_first, stage_last, error_msg);
        const uint64_t elapsed= ElapsedUs(started);
        dt_stage_counters.merge_us.fetch_add(elapsed, std::memory_order_relaxed);
        dt_stage_counters.last_merge_us.store(elapsed, std::memory_order_relaxed);
        uint64_t cpu_after= 0;
        if (cpu_known && ThreadCpuUs(cpu_after))
        {
          const uint64_t cpu_used= cpu_after > cpu_before ? cpu_after - cpu_before : 0;
          dt_stage_counters.merge_cpu_us.fetch_add(cpu_used, std::memory_order_relaxed);
          dt_stage_counters.last_merge_cpu_us.store(cpu_used, std::memory_order_relaxed);
        }
        if (failed)
          return true;
      }
      set_batch_state(BatchState::UNDEFINED);
      return false;
    }
    catch (const std::exception &e)
    {
      error_msg= e.what();
      lose_transaction("the batch could not be written");
      return true;
    }
    catch (...)
    {
      error_msg= "unknown exception";
      return true;
    }
  }

  bool has_buffered_rows() const
  {
    return m_appenders && !m_appenders->is_empty();
  }

  bool reads_buffered_rows(const TABLE_LIST *tables) const;

  void lose_transaction(const char *reason);

  /** Whether buffered rows are images of row events, see DeltaAppender */
  bool switches_order(const TABLE *table, bool in_order) const;

  bool rewrite_table(TABLE *table);

  void set_rows_order(bool in_order, bool replaces)
  {
    m_rows_in_order= in_order;
    m_rows_replace= replaces;
  }

  /** The statement changed a table in DuckDB, not only the buffer */
  void statement_wrote()
  {
    m_statement_wrote= true;
    m_writes++;
  }

  uint64_t writes() const { return m_writes; }

  bool statement_is_clean() const
  {
    return !m_statement_wrote &&
           !(m_appenders && m_appenders->has_statement_rows());
  }

  void set_begin_query(query_id_t id) { m_begin_query= id; }
  bool began_in(query_id_t id) const { return m_begin_query == id; }

  void start_statement()
  {
    if (!m_statement_started && m_appenders)
      m_appenders->start_statement();
    m_statement_started= true;
  }

  /** A statement of a longer transaction succeeded */
  void end_statement(bool changed)
  {
    m_earlier_changes|= changed;
    m_statement_started= m_statement_wrote= false;
  }

  /**
    Undo a failed statement of a longer transaction. DuckDB has no savepoints:
    rows that are not in the buffer only can go with the whole transaction. If
    earlier statements changed something, the transaction becomes invalid and
    its COMMIT fails.
  */
  bool undo_statement(std::string &error_msg);

  DeltaAppender *get_appender(TABLE *table);

  DeltaAppender *find_appender(TABLE *table) const;
  void record_keys(TABLE *table);

  int append_row_insert(TABLE *table, const MY_BITMAP *blob_map);

  int append_row_update(TABLE *table, const uchar *old_row);

  int append_row_delete(TABLE *table);

  void set_in_copy_ddl(bool in) { in_copy_ddl= in; }
  bool is_in_copy_ddl() const { return in_copy_ddl; }

  void set_batch_state(BatchState state)
  {
    batch_state= state;
    if (state == BatchState::UNDEFINED && m_appenders)
      m_appenders->forget_keyed_tables();
  }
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

  void add_background_reader(THD *thd, THD *reader);
  void remove_background_reader(THD *reader);

  /* A parse error ends the transaction of the connection that parses */
  duckdb::Connection &parse_connection();
  /* The same connection, looking for tables in this database */
  duckdb::Connection &bind_connection(THD *thd, const std::string &schema);

private:
  std::mutex m_interrupt_mutex;
  std::vector<THD *> m_background_readers;
  std::shared_ptr<duckdb::Connection> m_con;
  std::shared_ptr<duckdb::Connection> m_parse_con;
  /** The connection a kill interrupts; null outside the window */
  duckdb::Connection *m_interruptible= nullptr;
  bool in_copy_ddl= false;
  BatchState batch_state;
  std::unique_ptr<DeltaAppenders> m_appenders;
  bool m_rows_in_order= false;
  bool m_rows_replace= false;
  query_id_t m_begin_query= 0;
  uint64_t m_writes{0};
  bool m_statement_started= false;
  bool m_statement_wrote= false;
  bool m_earlier_changes= false;
  ulonglong m_select_rejection_query_id= 0;
  std::string m_select_rejection_reason;
  ulonglong m_select_fallback_warning_query_id= 0;
  bool m_select_fallback_warned= false;
  std::map<std::string, bool> m_fk_tables;
  std::set<std::string> m_moved_sequences;
  std::set<std::pair<const void *, uint64_t>> m_seen_loads;

  /* Cached session variable values — propagated to DuckDB on change */
  ulonglong m_merge_join_threshold= 4611686018427387904ULL;
  ulonglong m_disabled_optimizers= 0;
  std::string m_explain_output_str;
  std::string m_current_timezone; /* zone DuckDB currently has */
  std::string m_unknown_timezone; /* last zone DuckDB rejected */
  int m_repeated_later= -1;       /* value of MARIADB_TZ_REPEATED_LATER_VAR */
  std::string m_system_timezone;  /* value of MARIADB_SYSTEM_TZ_VAR */
  ulong m_default_week_format= 0;
  bool m_tz_rules_set= false;     /* MARIADB_TZ_RULES_VAR is set */
  std::string m_collation;
  std::string m_parse_collation;
};

/** Return the THD's DuckDB context, creating it on first use. */
DuckdbThdContext *get_thd_context(THD *thd);

void kill_background_reader(THD *reader);

/** Return true (and push ER_XAER_RMFAIL) when THD is inside an XA
    transaction.  DuckDB does not support XA. */
bool reject_xa_if_active(THD *thd);

ulong get_thd_lock_wait_timeout(THD *thd);

/** Return true when THD is a replication applier thread. */
bool thd_is_replication_applier(THD *thd);

/** Return true when THD applies row events (replication or BINLOG). */
bool thd_is_row_injection(THD *thd);
bool thd_is_binlog_row_injection(THD *thd);

} // namespace myduck
