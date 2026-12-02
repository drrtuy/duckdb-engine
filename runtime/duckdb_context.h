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

#include "duckdb_manager.h"
#include "duckdb_query.h"
#include "delta_appender.h"

#include <my_global.h>
#include <my_bitmap.h>
#include <atomic>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>
#include <unordered_map>

#include <mutex>

class THD;
class Item;
struct TABLE;
struct st_key;
typedef struct st_key KEY;

namespace myduck
{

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
    end_key_hooks(false);
  }

  struct KeyHook
  {
    virtual ~KeyHook() {}
    virtual void before_commit()= 0;
    virtual void after_end(bool committed)= 0;
  };

  KeyHook *key_hook(const void *owner) const
  {
    for (const auto &h : m_key_hooks)
      if (h.first == owner)
        return h.second.get();
    return nullptr;
  }

  KeyHook *add_key_hook(const void *owner, std::unique_ptr<KeyHook> hook)
  {
    m_key_hooks.emplace_back(owner, std::move(hook));
    return m_key_hooks.back().second.get();
  }

  uint64_t key_hook_generation() const { return m_key_hook_gen; }

  void end_key_hooks(bool committed)
  {
    for (auto &h : m_key_hooks)
      h.second->after_end(committed);
    m_key_hooks.clear();
    m_key_hook_gen= next_key_hook_generation();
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

    try
    {
      m_con->SetAutoCommit(false);
    }
    catch (std::exception &ex)
    {
      error_msg= duckdb::ErrorData(ex).Message();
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
      for (auto &h : m_key_hooks)
        h.second->before_commit();
      if (commit_direct(error_msg))
        return true;
    }
    set_batch_state(BatchState::UNDEFINED);
    end_key_hooks(true);
    stmt_end();
    txn_doomed= false;
    return false;
  }

  /** Prepared plan of a pushed-down SELECT, null when it cannot be cached. */
  duckdb::PreparedStatement *cached_statement(const std::string &query);
  void drop_cached_statement(const std::string &query);

  bool stream_open= false;

  bool duckdb_trans_rollback(std::string &error_msg)
  {
    if (m_appenders)
    {
      m_appenders->discard_all();
      m_appenders.reset();
    }

    if (!m_con)
      return true;

    stream_open= false;
    stmt_end();
    if (m_con->HasActiveTransaction())
    {
      auto result= duckdb_query(*m_con, "ROLLBACK");
      if (result->HasError())
      {
        error_msg= result->GetError().c_str();
        end_key_hooks(false);
        return true;
      }
    }
    set_batch_state(BatchState::UNDEFINED);
    end_key_hooks(false);
    txn_doomed= false;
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

  int (*pre_flush)(THD *, DuckdbThdContext *)= nullptr;
  THD *pre_flush_thd= nullptr;

  bool flush_appenders(std::string &error_msg,
                       uint64_t *missing_rows= nullptr,
                       bool idempotent= false)
  {
    if (m_appenders && m_appenders->any_pending())
      stmt_flushed= true;
    if (pre_flush && !txn_direct && m_appenders && m_appenders->any_pending() &&
        pre_flush(pre_flush_thd, this))
    {
      error_msg= "waiting for prior transactions failed";
      return true;
    }
    if (m_appenders && !m_appenders->is_empty())
    {
      if (m_appenders->flush_all(idempotent, error_msg, missing_rows))
        return true;
    }
    set_batch_state(BatchState::UNDEFINED);
    return false;
  }

  bool txn_touched() const
  {
    return m_appenders && m_appenders->txn_touched();
  }

  bool appenders_idle() const { return !m_appenders || m_appenders->all_idle(); }

  bool table_pending(const std::string &schema, const std::string &table) const
  {
    return m_appenders && m_appenders->pending(schema, table);
  }

  bool txn_rollback_to_mark()
  {
    if (txn_direct)
      return true;
    if (m_appenders && m_appenders->txn_rollback_all())
      return true;
    set_batch_state(BatchState::UNDEFINED);
    return false;
  }

  bool txn_direct= false;

  uint64_t stmt_appended= 0;
  uint64_t stmt_sql_rows= 0;
  bool stmt_flushed= false;
  bool txn_doomed= false;

  void stmt_begin()
  {
    stmt_appended= 0;
    stmt_sql_rows= 0;
    stmt_flushed= false;
    if (m_appenders && !txn_direct)
      m_appenders->txn_mark_all();
  }

  bool stmt_rollback()
  {
    bool wrote= stmt_appended || stmt_sql_rows;
    bool sql= stmt_sql_rows != 0;
    bool flushed= stmt_flushed;
    stmt_end();
    if (!wrote)
      return false;
    return sql || flushed || txn_rollback_to_mark();
  }

  void stmt_end()
  {
    stmt_appended= 0;
    stmt_sql_rows= 0;
    stmt_flushed= false;
  }

  DeltaAppender *get_appender(TABLE *table);

  int appender_key_state(TABLE *table, const uchar *rec);

  void set_log_ops(bool on)
  {
    if (!on && !m_appenders)
      return;
    if (!m_appenders)
      m_appenders= std::make_unique<DeltaAppenders>(m_con);
    m_appenders->set_log_ops(on);
  }

  bool all_logged() const { return !m_appenders || m_appenders->all_logged(); }

  bool any_pending() const { return m_appenders && m_appenders->any_pending(); }

  bool ops_over(size_t n) const
  {
    return m_appenders && m_appenders->ops_over(n);
  }

  bool take_txn(std::vector<ApplyPart> &parts)
  {
    return m_appenders && m_appenders->take_txn(parts);
  }

  DeltaAppender *get_appender_like(const ApplyCfg &cfg)
  {
    if (!m_appenders)
      m_appenders= std::make_unique<DeltaAppenders>(m_con);
    return m_appenders->get_appender_like(cfg);
  }

  bool restart_txn(std::string &error_msg);

  void collect_delete_keys(std::vector<std::string> &keys)
  {
    if (m_appenders)
      m_appenders->collect_delete_keys(keys);
  }

  void collect_gtid_pos_tables(std::vector<std::string> &tables)
  {
    if (m_appenders)
      m_appenders->collect_gtid_pos_tables(tables);
  }

  uint64_t gtid_rows_since_prune= 0;
  bool prune_gtid_pos_tables(const std::vector<std::string> &tables,
                             std::string &error_msg);

  std::vector<std::string> held_keys;
  const std::string *last_delete_key(TABLE *table)
  {
    DeltaAppender *d= get_appender(table);
    if (!d || d->delete_keys().empty())
      return nullptr;
    return &d->delete_keys().back();
  }
  bool force_mixed= false;
  bool pos_valid= false;
  bool pos_table_ready= false;
  uint32 pos_domain= 0;
  ulonglong pos_server= 0;
  ulonglong pos_seq= 0;
  bool write_apply_pos(std::string &error_msg)
  {
    if (!pos_valid)
      return false;
    if (!pos_table_ready)
    {
      auto r= duckdb_query(*m_con,
                           "CREATE TABLE IF NOT EXISTS main.mdb_apply_pos "
                           "(domain_id UBIGINT PRIMARY KEY, server_id UBIGINT, "
                           "seq_no UBIGINT)");
      if (r->HasError())
      {
        error_msg= r->GetError();
        return true;
      }
      pos_table_ready= true;
    }
    auto d= duckdb_query(*m_con,
                         "DELETE FROM main.mdb_apply_pos WHERE domain_id = " +
                             std::to_string(pos_domain));
    if (d->HasError())
    {
      error_msg= d->GetError();
      return true;
    }
    auto r= duckdb_query(*m_con,
                         "INSERT INTO main.mdb_apply_pos VALUES (" +
                             std::to_string(pos_domain) + ", " +
                             std::to_string(pos_server) + ", " +
                             std::to_string(pos_seq) + ")");
    if (r->HasError())
    {
      error_msg= r->GetError();
      return true;
    }
    pos_valid= false;
    return false;
  }

  int append_row_insert(TABLE *table, const MY_BITMAP *blob_map);

  int append_row_update(TABLE *table, const uchar *old_row);

  int append_row_delete(TABLE *table, const uchar *old_row= nullptr);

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
  static uint64_t next_key_hook_generation()
  {
    static std::atomic<uint64_t> generation{0};
    return ++generation;
  }
  std::vector<std::pair<const void *, std::unique_ptr<KeyHook>>> m_key_hooks;
  uint64_t m_key_hook_gen= next_key_hook_generation();
  bool commit_direct(std::string &error_msg);
  std::shared_ptr<duckdb::Connection> m_con;
  std::mutex m_interrupt_mutex;
  /** The connection a kill interrupts; null outside the window */
  duckdb::Connection *m_interruptible= nullptr;
  bool in_copy_ddl= false;
  BatchState batch_state;
  std::unique_ptr<DeltaAppenders> m_appenders;
  const TABLE *m_cached_table= nullptr;
  const void *m_cached_share= nullptr;
  DeltaAppender *m_cached_appender= nullptr;
  uint64_t m_cached_epoch= 0;

  /* Cached session variable values — propagated to DuckDB on change */
  ulonglong m_merge_join_threshold= 4611686018427387904ULL;
  ulonglong m_disabled_optimizers= 0;
  std::string m_explain_output_str;
  std::string m_current_schema;
  std::unordered_map<std::string,
                     duckdb::unique_ptr<duckdb::PreparedStatement>>
      m_stmt_cache;
  uint64_t m_stmt_cache_epoch= 0;
  static const size_t max_cached_stmts= 64;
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

void thd_applier_gtid(THD *thd, uint32 *domain, ulonglong *server,
                      ulonglong *seq);

int thd_wait_prior_commit(THD *thd);

bool thd_other_rw_engine(THD *thd, const handlerton *self);

/** Return true when THD applies row events (replication or BINLOG). */
bool thd_is_row_injection(THD *thd);

bool thd_dml_has_order_or_limit(THD *thd);
bool thd_has_narrow_decimal_math(THD *thd);
bool thd_reads_table_only(THD *thd, const TABLE_SHARE *share);

bool cond_fixes_key(const Item *cond, const KEY *key);

} // namespace myduck
