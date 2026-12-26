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
#include "duckdb_table_changes.h"
#include "duckdb_mariadb_round.h"
#include "duckdb_change_log.h"
#include "duckdb_key_locks.h"
#include "duckdb_parallel_apply.h"
#include "delta_appender.h"
#include "duckdb_savepoints.h"

#include <my_global.h>
#include <my_bitmap.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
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

/** Counts transactions with changes that ended, for statements that wait for one */
class EndedTransactions
{
public:
  uint64_t count()
  {
    std::lock_guard<std::mutex> guard(m_mutex);
    return m_count;
  }
  void add()
  {
    {
      std::lock_guard<std::mutex> guard(m_mutex);
      m_count++;
    }
    m_ended.notify_all();
  }
  /** Until one more than @p seen has ended, but not longer than @p limit */
  void wait(uint64_t seen, std::chrono::milliseconds limit)
  {
    std::unique_lock<std::mutex> lock(m_mutex);
    m_ended.wait_for(lock, limit, [&] { return m_count != seen; });
  }

private:
  std::mutex m_mutex;
  std::condition_variable m_ended;
  uint64_t m_count= 0;
};

inline EndedTransactions ended_transactions;

enum class BatchState
{
  UNDEFINED= 0,
  NOT_IN_BATCH,
  IN_INSERT_ONLY_BATCH,
  IN_MIX_BATCH
};

struct KeyFilter;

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

  uint64_t replaced_before() const { return m_replaced_before; }
  /** A stored program has started the transaction, with no change before it */
  bool began_in_program() const { return m_began_in_program; }
  void set_began_in_program(bool in_program)
  {
    m_began_in_program= in_program;
  }
  void snapshot_begins()
  {
    m_replaced_before= replaced_tables();
    m_unchanged_tables.clear();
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
      const bool is_first= !m_con->HasActiveTransaction();
      const bool applies= applies_rows();
      m_applied_rows.begin_statement(is_first, applies);
      if (!is_first)
      {
        if (m_applies_in_parallel && !applies)
          parallel_apply.set_unknown(this);
        return false;
      }

      forget_old_savepoints();
      pause_after_conflicts();
      m_ended_before= ended_transactions.count();
      const uint64_t replaced_before= replaced_tables();
      if (begin_in_duckdb(error_msg))
        return true;
      register_applier(applies);
      m_replaced_before= replaced_before;
      m_unchanged_tables.clear();
      note_seen_transactions();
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

  /** Whether the open transaction writes to a database */
  bool changes_data() const;

  /** @param is_last  whether no other COMMIT of the same transaction follows */
  bool duckdb_trans_commit(std::string &error_msg, bool is_last= false)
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
        if (m_savepoints.drop_all(*m_con, error_msg))
          return true;
        const bool changed= changes_data();
        const bool failed= commit_transaction(*m_con, error_msg);
        unregister_applier(failed    ? ParallelApply::End::ROLLBACK
                           : is_last ? ParallelApply::End::COMMIT
                                     : ParallelApply::End::PARTIAL_COMMIT);
        if (changed)
          ended_transactions.add();
        key_locks.unlock(m_locked_keys);
        if (failed)
          return true;
      }
      set_batch_state(BatchState::UNDEFINED);
      m_fk_tables.clear();
      m_earlier_changes= false;
      end_statement(false);
      m_earlier_statements= m_repeats_duplicates= false;
      m_conflicts= 0;
      m_committed_tables= std::move(m_written_tables);
      m_written_tables.clear();
      m_inserted_keys.clear();
      m_key_filters.clear();
      m_key_use= {};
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

  /** @param wakes_others  see EndedTransactions */
  bool duckdb_trans_rollback(std::string &error_msg, bool wakes_others= true)
  {
    const bool ends= wakes_others && !m_restarting;
    if (!m_restarting)
      key_locks.unlock(m_locked_keys);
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
        wakes_others= wakes_others && changes_data();
        auto result= duckdb_query(*m_con, "ROLLBACK");
        unregister_applier(ParallelApply::End::ROLLBACK);
        if (wakes_others)
          ended_transactions.add();
        if (result->HasError())
        {
          error_msg= result->GetError().c_str();
          return true;
        }
      }
      m_savepoints.forget_changes();
      m_savepoints.release(m_statement_savepoint);
      set_batch_state(BatchState::UNDEFINED);
      m_fk_tables.clear();
      m_earlier_changes= false;
      end_statement(false);
      m_earlier_statements= m_repeats_duplicates= false;
      m_inserted_keys.clear();
      m_key_filters.clear();
      if (ends)
      {
        m_key_use= {};
        m_written_tables.clear();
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
    Whether a table takes part in a FOREIGN KEY, as child or parent, as
    looked up in this transaction. Cached until the transaction ends or a
    DDL of this thread, which can change it. Another session cannot change
    the answer for a child meanwhile (it holds the child's MDL), but may
    create a child of a parent: the parent is then not recognised as one
    until the next transaction, and its rows stay buffered meanwhile.
    Key: "db.table", lower case.
  */
  std::map<std::pair<ulonglong, std::string>, bool> &fk_tables()
  {
    return m_fk_tables;
  }

  duckdb::Connection &get_connection() { return *m_con; }

  /**
    The transaction can depend on others up to this ticket, which the binary log may
    not have yet. It must not get into one group with them there, for the
    transactions of a group are applied in parallel.
  */
  uint64_t seen_ticket() const { return m_seen_ticket; }
  KeyUse &key_use() { return m_key_use; }
  AppliedRows &applied_rows() { return m_applied_rows; }

  /** See ParallelApply */
  bool applies_in_parallel() const { return m_applies_in_parallel; }
  /** Whether the snapshot has all earlier transactions of the source */
  bool sees_earlier() const { return m_sees_earlier; }
  void set_sees_earlier() { m_sees_earlier= true; }
  bool has_applied_rows() const { return m_has_applied_rows; }
  void set_has_applied_rows() { m_has_applied_rows= true; }
  bool had_conflict() const { return m_conflicts; }
  /** Whether no later transaction can have claims from before this one */
  bool restarted_later() const { return m_restarted_later; }
  void set_restarted_later() { m_restarted_later= true; }
  /** Take a new snapshot, before the first change */
  bool renew_snapshot(std::string &error_msg)
  {
    return rollback_and_go_on(error_msg, false) || duckdb_trans_begin(error_msg);
  }

  /**
    Set from the COMMIT in prepare() until MariaDB has committed too, see
    CommitOrder.
  */
  uint64_t commit_ticket= 0;
  /** The transaction gets a place in the binary log, and is there already */
  bool commit_to_log= false, commit_logged= false;

  DdlStatement &ddl_statement() { return m_ddl_statement; }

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
      return true;
    }
    catch (...)
    {
      error_msg= "unknown exception";
      return true;
    }
  }

  /**
    Row ids stay valid until the transaction ends: no checkpoint moves rows.
    May throw.
  */
  void keep_row_ids();

  bool has_buffered_rows() const
  {
    return m_appenders && !m_appenders->is_empty();
  }

  /** Whether buffered rows are images of row events, see DeltaAppender */
  bool rows_in_order() const { return m_rows_in_order; }
  void set_rows_in_order(bool in_order) { m_rows_in_order= in_order; }

  /** Whether lock_keys() has anything to do */
  bool may_lock_keys(bool waits) const
  {
    return waits || m_locked_keys.size() < KeyLocks::MOST;
  }

  /**
    Lock keys that the statement inserts.
    @param waits  wait for other transactions that insert them, if that cannot
                  cause a deadlock, and see their rows then
    @return a handler error, 0 also if not all could be locked
  */
  int lock_keys(THD *thd, const std::vector<uint64_t> &keys, bool waits);

  /** A conflict with another transaction has ended this one */
  void note_conflict() { m_conflicts++; }

  /**
    Whether a duplicate key is new since the transaction began, although the
    statement asks MariaDB to find such rows: it should be repeated.
  */
  bool lost_race_for_key()
  {
    return m_repeats_duplicates && ended_transactions.count() != m_ended_before;
  }

  /**
    Tables that the transaction has found unchanged. They stay so, because it
    has a lock on them until its end or until ROLLBACK TO SAVEPOINT.
  */
  void note_unchanged_table(ulonglong table, bool writes)
  {
    m_unchanged_tables.insert({table, writes});
  }
  bool has_unchanged_table(ulonglong table, bool writes) const
  {
    return m_unchanged_tables.count({table, writes}) > 0;
  }
  void note_written_table(const std::string &name)
  {
    m_written_tables.insert(name);
  }
  /** Those that the last transaction has written to */
  std::string committed_tables() const
  {
    std::string names;
    for (const auto &name : m_committed_tables)
      names+= (names.empty() ? "" : ", ") + name;
    return names;
  }

  InsertedKeys &inserted_keys() { return m_inserted_keys; }
  /** What handlers know about the unique keys of a table, by its path, for the
      rest of the transaction */
  std::map<std::string, std::shared_ptr<KeyFilter>> &key_filters()
  {
    return m_key_filters;
  }

  bool has_lost_snapshot() const
  {
    return duckdb_trans_invalidated() && !m_earlier_changes &&
           !m_savepoints.are_set();
  }

  /** Whether the statement can be undone without a trace: it is the first one */
  bool is_first_statement() const
  {
    return !m_earlier_statements && !m_earlier_changes && !m_statement_wrote &&
           !has_buffered_rows() && !m_savepoints.are_set();
  }

  /** The statement changed a table in DuckDB, not only the buffer */
  void statement_wrote() { m_statement_wrote= true; }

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
    m_earlier_statements= true;
    m_statement_started= m_statement_wrote= false;
    m_statement_savepoint= 0;
    m_inserted_keys.end_statement();
  }

  /**
    A statement after a SAVEPOINT is about to write: if it fails, only its own
    changes are undone. The next two functions belong to it.
  */
  bool begin_undoable_statement(std::string &error_msg);
  /** If the statement has ended without a write, nobody has released it */
  void forget_statement_savepoint()
  {
    if (m_statement_savepoint)
      m_savepoints.release(m_statement_savepoint);
    m_statement_savepoint= 0;
  }
  /** A SAVEPOINT was there when the outermost statement started */
  void set_has_savepoint(bool has) { m_has_savepoint= has; }
  bool has_savepoint() const { return m_has_savepoint; }
  bool end_undoable_statement(std::string &error_msg);

  /**
    Undo a failed statement of a longer transaction. DuckDB has no savepoints:
    without a SAVEPOINT of the transaction, rows that are not in the buffer only
    can go with the whole transaction. If earlier statements changed something,
    the transaction becomes invalid and its COMMIT fails.
  */
  bool undo_statement(std::string &error_msg);

  Savepoints &savepoints() { return m_savepoints; }

  /** See Savepoints::before_change(); fills in the table of the change */
  bool save_rows(const TABLE *table, RowChange change, std::string &error_msg);
  bool rollback_to_savepoint(unsigned number, std::string &error_msg);
  /** Those of an earlier transaction of the session */
  void forget_old_savepoints();
  bool rollback_and_go_on(std::string &error_msg, bool wakes_others= true);

private:
  bool start_again(std::string &error_msg);
  void pause_after_conflicts();
  void note_seen_transactions();
  static bool applies_rows();
  void register_applier(bool applies_rows);
  void unregister_applier(ParallelApply::End how)
  {
    if (m_applies_in_parallel)
      parallel_apply.end(this, how);
    m_applies_in_parallel= false;
  }

public:

  DeltaAppender *get_appender(TABLE *table);

  int append_row_insert(TABLE *table, const MY_BITMAP *blob_map);

  int append_row_update(TABLE *table, longlong row_id, const uchar *old_row);

  int append_row_delete(TABLE *table, longlong row_id);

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

  /* A parse error ends the transaction of the connection that parses */
  duckdb::Connection &parse_connection();
  /* The same connection, looking for tables in this database */
  duckdb::Connection &bind_connection(const std::string &schema);

  void add_background_reader(THD *thd, THD *reader);
  void remove_background_reader(THD *reader);

private:
  std::shared_ptr<duckdb::Connection> m_con;
  std::shared_ptr<duckdb::Connection> m_parse_con;
  std::mutex m_interrupt_mutex;
  /** The connection a kill interrupts; null outside the window */
  duckdb::Connection *m_interruptible= nullptr;
  std::vector<THD *> m_background_readers;
  bool in_copy_ddl= false;
  BatchState batch_state;
  std::unique_ptr<DeltaAppenders> m_appenders;
  bool m_rows_in_order= false;
  bool m_statement_started= false;
  bool m_statement_wrote= false;
  uint64_t m_replaced_before= 0;
  bool begin_in_duckdb(std::string &error_msg);
  std::set<std::pair<ulonglong, bool>> m_unchanged_tables;
  bool m_began_in_program= false;
  bool m_earlier_changes= false;
  bool m_earlier_statements= false;
  /** A statement of the transaction handles duplicate keys itself */
  bool m_repeats_duplicates= false;
  bool m_restarting= false;
  uint64_t m_ended_before= 0;
  /** Since the last COMMIT */
  uint m_conflicts= 0;
  std::vector<uint64_t> m_locked_keys;
  InsertedKeys m_inserted_keys;
  std::map<std::string, std::shared_ptr<KeyFilter>> m_key_filters;
  std::set<std::string> m_written_tables, m_committed_tables;
  uint64_t m_seen_ticket= 0;
  AppliedRows m_applied_rows;
  bool m_applies_in_parallel= false;
  bool m_sees_earlier= false;
  bool m_has_applied_rows= false;
  bool m_restarted_later= false;
  KeyUse m_key_use;
  ulonglong m_select_rejection_query_id= 0;
  std::string m_select_rejection_reason;
  ulonglong m_select_fallback_warning_query_id= 0;
  bool m_select_fallback_warned= false;
  std::map<std::pair<ulonglong, std::string>, bool> m_fk_tables;
  DdlStatement m_ddl_statement;
  Savepoints m_savepoints;
  /** The one of the running statement, or 0 */
  unsigned m_statement_savepoint= 0;
  bool m_has_savepoint= false;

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
};

/** Return the THD's DuckDB context, creating it on first use. */
DuckdbThdContext *get_thd_context(THD *thd);

void kill_background_reader(THD *reader);

/** Return true (and push ER_XAER_RMFAIL) when THD is inside an XA
    transaction.  DuckDB does not support XA. */
bool reject_xa_if_active(THD *thd);

/** Return true when THD is a replication applier thread. */
bool thd_is_replication_applier(THD *thd);

/** duckdb_lock_wait_timeout in seconds */
ulong get_thd_lock_wait_timeout(THD *thd);

/** Return true when THD applies row events (replication or BINLOG). */
bool thd_is_row_injection(THD *thd);
/** Of a parallel applier */
ParallelApply::Position applied_position(const THD *thd);
bool thd_is_binlog_row_injection(THD *thd);

} // namespace myduck
