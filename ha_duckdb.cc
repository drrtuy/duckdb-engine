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

#include "ha_duckdb.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <atomic>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <thread>
#include <unordered_map>

#include <my_global.h>
#include <mysql/plugin.h>
#include <mysql/plugin_function.h>
#include "bridge/bridge.h"
#include "duckdb_manager.h"

#include <atomic>
#include <chrono>
#include <thread>
#include "sql_class.h"
#include "sql_table.h"
#include "key.h"

#include "duckdb_manager.h"
#include "duckdb_context.h"
#include "duckdb_query.h"
#include "duckdb_config.h"
#include "duckdb_types.h"
#include "duckdb_select.h"
#include "ddl_convertor.h"
#include "dml_convertor.h"
#include "row_helpers.h"
#include "ha_duckdb_pushdown.h"
#include "ha_duckdb_quack.h"
#include "duckdb_log.h"
#include "wal_group_sync.h"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/duck_table_entry.hpp"
#include "duckdb/catalog/catalog_entry/index_catalog_entry.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/execution/index/art/art.hpp"
#include "duckdb/execution/index/art/art_key.hpp"
#include "duckdb/execution/index/art/iterator.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/constraints/bound_not_null_constraint.hpp"
#include "duckdb/parser/constraints/not_null_constraint.hpp"
#include "duckdb/storage/table/delete_state.hpp"
#include "duckdb/storage/table/update_state.hpp"
#include "duckdb/transaction/meta_transaction.hpp"
#include "duckdb/storage/data_table.hpp"
#include "duckdb/storage/table/data_table_info.hpp"
#include "duckdb/storage/table/scan_state.hpp"
#include "duckdb/transaction/duck_transaction.hpp"
#include "duckdb/transaction/duck_transaction_manager.hpp"
#include "duckdb/transaction/local_storage.hpp"

/* Global status counters */
struct duckdb_status_t
{
  ulonglong duckdb_rows_insert;
  ulonglong duckdb_rows_update;
  ulonglong duckdb_rows_delete;
  ulonglong duckdb_rows_insert_in_batch;
  ulonglong duckdb_rows_update_in_batch;
  ulonglong duckdb_rows_delete_in_batch;
  ulonglong duckdb_rows_update_by_key;
  ulonglong duckdb_rows_delete_by_key;
  ulonglong duckdb_commit;
  ulonglong duckdb_rollback;
  ulonglong duckdb_index_lookups;
  ulonglong duckdb_select_pushdowns;
};

static duckdb_status_t srv_duckdb_status;

/* Plugin variables */
static my_bool copy_ddl_in_batch= TRUE;
static my_bool dml_in_batch= TRUE;
static my_bool update_modified_column_only= TRUE;
static ulonglong autoinc_cache_size= 1000;
static ulonglong apply_group_size= 1;
static ulonglong apply_group_ms= 200;
static ulonglong scan_page_rows= 524288;
static my_bool apply_track_position= FALSE;

static handler *duckdb_create_handler(handlerton *hton, TABLE_SHARE *table,
                                      MEM_ROOT *mem_root);

handlerton *duckdb_hton;

/* ----- Per-thread context via thd_get_ha_data / thd_set_ha_data ----- */

static myduck::DuckdbThdContext *get_duckdb_context(THD *thd)
{
  auto *ctx= static_cast<myduck::DuckdbThdContext *>(
      thd_get_ha_data(thd, duckdb_hton));
  if (!ctx)
  {
    ctx= new myduck::DuckdbThdContext();
    thd_set_ha_data(thd, duckdb_hton, ctx);
  }
  return ctx;
}

/* ----- Transaction callbacks ----- */

extern "C" int thd_rpl_deadlock_check(MYSQL_THD thd, MYSQL_THD other_thd);

static std::mutex apply_holders_mutex;
static std::unordered_map<std::string, THD *> apply_holders;
static std::condition_variable apply_holders_cv;
static my_bool apply_key_locks= FALSE;
static my_bool two_phase_commit= TRUE;

static void apply_holders_release(THD *thd, myduck::DuckdbThdContext *ctx)
{
  if (ctx->held_keys.empty())
    return;
  std::lock_guard<std::mutex> guard(apply_holders_mutex);
  for (const auto &key : ctx->held_keys)
  {
    auto it= apply_holders.find(key);
    if (it != apply_holders.end() && it->second == thd)
      apply_holders.erase(it);
  }
  ctx->held_keys.clear();
  apply_holders_cv.notify_all();
}

static int apply_lock_key(THD *thd, myduck::DuckdbThdContext *ctx,
                          const std::string *key)
{
  if (!key || !apply_key_locks || opt_slave_parallel_threads == 0 ||
      !myduck::thd_is_replication_applier(thd))
    return 0;
  std::unique_lock<std::mutex> lk(apply_holders_mutex);
  THD *reported= nullptr;
  for (;;)
  {
    auto it= apply_holders.find(*key);
    if (it == apply_holders.end())
    {
      apply_holders.emplace(*key, thd);
      ctx->held_keys.push_back(*key);
      return 0;
    }
    if (it->second == thd)
      return 0;
    THD *other= it->second;
    if (other != reported)
    {
      reported= other;
      lk.unlock();
      thd_rpl_deadlock_check(thd, other);
      lk.lock();
      continue;
    }
    apply_holders_cv.wait_for(lk, std::chrono::milliseconds(5));
    if (thd_killed(thd))
      return HA_ERR_LOCK_DEADLOCK;
  }
}

static bool is_duckdb_conflict(const std::string &msg)
{
  return msg.find("Conflict on") != std::string::npos ||
         msg.find("TransactionContext Error") != std::string::npos;
}

static bool applier_idempotent()
{
  return slave_exec_mode_options == SLAVE_EXEC_MODE_IDEMPOTENT;
}

static int duckdb_applier_flush(THD *thd, myduck::DuckdbThdContext *ctx,
                                std::string &error_msg,
                                uint64_t *missing_rows)
{
  if (!myduck::thd_is_replication_applier(thd))
    return ctx->flush_appenders(error_msg, missing_rows);
  std::vector<std::string> keys;
  ctx->collect_delete_keys(keys);
  if (!ctx->flush_appenders(error_msg, missing_rows, applier_idempotent()))
  {
    if (!keys.empty())
    {
      std::lock_guard<std::mutex> guard(apply_holders_mutex);
      for (const auto &key : keys)
        apply_holders[key]= thd;
      ctx->held_keys.insert(ctx->held_keys.end(), keys.begin(), keys.end());
    }
    return 0;
  }
  if (is_duckdb_conflict(error_msg) && !keys.empty())
  {
    std::lock_guard<std::mutex> guard(apply_holders_mutex);
    for (const auto &key : keys)
    {
      auto it= apply_holders.find(key);
      if (it != apply_holders.end() && it->second != thd)
        thd_rpl_deadlock_check(thd, it->second);
    }
  }
  return 1;
}

static std::atomic<bool> apply_group_lost{false};

static void group_lost(uint64_t txns, const char *why)
{
  if (!txns)
    return;
  apply_group_lost.store(true);
  sql_print_error("DuckDB: %llu grouped applied transaction(s) were discarded "
                  "(%s). gtid_slave_pos is ahead of the DuckDB data, so the "
                  "replication applier is blocked from writing DuckDB tables "
                  "until the server restarts. With mysql.gtid_slave_pos_duckdb "
                  "the restart reloads the committed position; otherwise the "
                  "DuckDB tables miss these transactions and must be reloaded "
                  "from the primary before START SLAVE.",
                  (unsigned long long) txns, why);
}

static bool par_grouping(THD *thd)
{
  return apply_group_size > 1 && myduck::thd_is_replication_applier(thd);
}

class ApplyWriter
{
public:
  int submit(std::vector<ApplyPart> &&txn)
  {
    std::call_once(m_once, [this] { m_thread= std::thread([this] { run(); }); });
    std::unique_lock<std::mutex> lk(m_mtx);
    size_t cap= (size_t) std::min<ulonglong>(
        std::max<ulonglong>(apply_group_size * 2, 64), 20000);
    while (!m_failed && m_queue.size() >= cap)
      m_done_cv.wait(lk);
    if (m_failed)
    {
      report_locked();
      return 1;
    }
    uint64_t seq= ++m_submitted;
    for (auto &part : txn)
      m_table_seq[part.cfg->schema + '\0' + part.cfg->table]= seq;
    m_queue.push_back(std::move(txn));
    m_last_submit_us= my_hrtime().val;
    m_cv.notify_one();
    return 0;
  }

  int drain()
  {
    std::unique_lock<std::mutex> lk(m_mtx);
    m_drainers++;
    m_cv.notify_one();
    while (!m_failed && (!m_queue.empty() || m_busy || m_pending))
      m_done_cv.wait(lk);
    m_drainers--;
    if (m_failed)
    {
      report_locked();
      return 1;
    }
    return 0;
  }

  bool failed()
  {
    std::lock_guard<std::mutex> lk(m_mtx);
    return m_failed;
  }

  bool uncommitted(const std::string &schema, const std::string &table)
  {
    std::lock_guard<std::mutex> lk(m_mtx);
    if (m_failed)
      return true;
    auto it= m_table_seq.find(schema + '\0' + table);
    return it != m_table_seq.end() && it->second > m_committed;
  }

  void report()
  {
    std::lock_guard<std::mutex> lk(m_mtx);
    report_locked();
  }

  void shutdown()
  {
    {
      std::lock_guard<std::mutex> lk(m_mtx);
      m_stop= true;
      m_cv.notify_one();
    }
    if (m_thread.joinable())
      m_thread.join();
  }

private:
  void report_locked()
  {
    if (m_err_code == ER_DUP_ENTRY || m_err_code == ER_KEY_NOT_FOUND)
      my_printf_error(m_err_code, "%s", MYF(0), m_err_msg.c_str());
    else
      my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC, m_err_msg.c_str(),
               "DuckDB");
  }

  void run()
  {
    m_ctx= new myduck::DuckdbThdContext();
    std::unique_lock<std::mutex> lk(m_mtx);
    for (;;)
    {
      if (!m_queue.empty())
      {
        std::deque<std::vector<ApplyPart>> batch;
        batch.swap(m_queue);
        m_busy= true;
        m_done_cv.notify_all();
        lk.unlock();
        uint64_t lost= 0;
        for (auto &txn : batch)
        {
          if (m_failed_local)
            lost++;
          else
            apply(txn);
        }
        batch.clear();
        lk.lock();
        if (lost)
          group_lost(lost, "the apply writer failed earlier");
        m_busy= false;
        m_done_cv.notify_all();
        continue;
      }
      ulonglong now= my_hrtime().val;
      ulonglong age= apply_group_ms * 1000;
      ulonglong idle= std::min<ulonglong>(age, 20000);
      if (m_pending && (m_stop || m_drainers || now - m_group_start_us >= age ||
                        (m_queue.empty() && now - m_last_submit_us >= idle)))
      {
        m_busy= true;
        lk.unlock();
        commit_group();
        lk.lock();
        m_busy= false;
        m_done_cv.notify_all();
        continue;
      }
      if (m_stop)
        break;
      m_cv.wait_for(lk, std::chrono::milliseconds(m_pending ? 5 : 50));
    }
    lk.unlock();
    delete m_ctx;
    m_ctx= nullptr;
  }

  void apply(std::vector<ApplyPart> &txn)
  {
    std::vector<DeltaAppender *> dst(txn.size(), nullptr);
    for (int attempt= 0; attempt < 2; attempt++)
    {
      bool ok= true;
      for (size_t i= 0; i < txn.size(); i++)
        if (!(dst[i]= m_ctx->get_appender_like(*txn[i].cfg)))
          ok= false;
      if (ok)
        break;
      if (attempt || !m_pending)
      {
        fail(HA_ERR_GENERIC, "could not open a DuckDB appender for a "
                             "replicated table", "an appender failed", 1);
        return;
      }
      if (!commit_group())
        return;
    }
    std::string error_msg;
    if (!m_pending)
    {
      m_group_start_us= my_hrtime().val;
      if (m_ctx->duckdb_trans_begin(error_msg))
      {
        fail(HA_ERR_GENERIC, error_msg, "BEGIN failed", 1);
        return;
      }
    }
    for (size_t i= 0; i < txn.size(); i++)
      if (dst[i]->replay(txn[i]))
      {
        fail(HA_ERR_GENERIC, dst[i]->last_error(), "the replay failed", 1);
        return;
      }
    std::lock_guard<std::mutex> lk(m_mtx);
    m_pending++;
    m_applied++;
    if (m_pending >= apply_group_size)
    {
      m_mtx.unlock();
      commit_group();
      m_mtx.lock();
    }
  }

  bool commit_group()
  {
    uint64_t n= m_pending;
    if (!n)
      return true;
    uint64_t upto= m_applied;
    std::string error_msg;
    uint64_t missing_rows= 0;
    if (m_ctx->flush_appenders(error_msg, &missing_rows, applier_idempotent()))
    {
      fail(HA_ERR_GENERIC, error_msg, "the group flush failed", n);
      return false;
    }
    if (missing_rows && slave_exec_mode_options == SLAVE_EXEC_MODE_STRICT)
    {
      fail(ER_KEY_NOT_FOUND,
           "Can't find record in 'DuckDB table': " +
               std::to_string(missing_rows) +
               " replicated row(s) to update or delete were missing",
           "rows to update or delete were missing", n);
      return false;
    }
    std::vector<std::string> gtid_tables;
    m_ctx->collect_gtid_pos_tables(gtid_tables);
    m_since_prune+= n;
    if (!gtid_tables.empty() && m_since_prune >= 1000)
    {
      m_since_prune= 0;
      if (m_ctx->prune_gtid_pos_tables(gtid_tables, error_msg))
      {
        fail(HA_ERR_GENERIC, error_msg, "pruning the position table failed", n);
        return false;
      }
    }
    if (m_ctx->duckdb_trans_commit(error_msg))
    {
      fail(HA_ERR_GENERIC, error_msg, "the DuckDB commit failed", n);
      return false;
    }
    std::lock_guard<std::mutex> lk(m_mtx);
    m_pending= 0;
    m_committed= upto;
    return true;
  }

  void fail(int code, const std::string &msg, const char *why, uint64_t n)
  {
    sql_print_error("DuckDB: apply writer: %s: %s", why, msg.c_str());
    std::string error_msg;
    m_ctx->duckdb_trans_rollback(error_msg);
    std::lock_guard<std::mutex> lk(m_mtx);
    group_lost(std::max<uint64_t>(n, m_pending), why);
    m_pending= 0;
    m_failed_local= true;
    m_failed= true;
    m_err_code= code;
    m_err_msg= msg;
    m_done_cv.notify_all();
  }

  std::mutex m_mtx;
  std::condition_variable m_cv;
  std::condition_variable m_done_cv;
  std::deque<std::vector<ApplyPart>> m_queue;
  std::once_flag m_once;
  std::thread m_thread;
  myduck::DuckdbThdContext *m_ctx= nullptr;
  bool m_busy= false;
  bool m_stop= false;
  int m_drainers= 0;
  uint64_t m_pending= 0;
  uint64_t m_submitted= 0;
  uint64_t m_applied= 0;
  uint64_t m_committed= 0;
  std::unordered_map<std::string, uint64_t> m_table_seq;
  ulonglong m_group_start_us= 0;
  ulonglong m_last_submit_us= 0;
  uint64_t m_since_prune= 0;
  bool m_failed= false;
  bool m_failed_local= false;
  int m_err_code= 0;
  std::string m_err_msg;
};

static ApplyWriter apply_writer;

static int duckdb_par_barrier(THD *thd, myduck::DuckdbThdContext *ctx,
                              bool flush_rows)
{
  if (ctx->txn_direct)
    return 0;
  if (myduck::thd_wait_prior_commit(thd))
    return HA_ERR_GENERIC;
  if (apply_writer.drain())
    return HA_ERR_GENERIC;
  std::string error_msg;
  if (ctx->restart_txn(error_msg))
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC, error_msg.c_str(),
             "DuckDB");
    return HA_ERR_GENERIC;
  }
  ctx->txn_direct= true;
  if (flush_rows && ctx->any_pending() &&
      ctx->flush_appenders(error_msg, nullptr, applier_idempotent()))
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC, error_msg.c_str(),
             "DuckDB");
    return HA_ERR_GENERIC;
  }
  return 0;
}

static int duckdb_par_pre_flush(THD *thd, myduck::DuckdbThdContext *ctx)
{
  return par_grouping(thd) ? duckdb_par_barrier(thd, ctx, false) : 0;
}

static int duckdb_par_big_txn(THD *thd, myduck::DuckdbThdContext *ctx)
{
  if (ctx->txn_direct || !ctx->ops_over(100000) || !par_grouping(thd))
    return 0;
  return duckdb_par_barrier(thd, ctx, true);
}

static int duckdb_par_commit(THD *thd, myduck::DuckdbThdContext *ctx)
{
  std::string error_msg;
  if (!ctx->txn_direct && ctx->all_logged() &&
      !myduck::thd_other_rw_engine(thd, duckdb_hton))
  {
    std::vector<ApplyPart> parts;
    if (ctx->take_txn(parts))
    {
      my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC,
               "could not hand the transaction to the apply writer",
               "DuckDB");
      ctx->duckdb_trans_rollback(error_msg);
      return 1;
    }
    if (ctx->restart_txn(error_msg))
    {
      my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC, error_msg.c_str(),
               "DuckDB");
      ctx->duckdb_trans_rollback(error_msg);
      return 1;
    }
    if (!parts.empty() && apply_writer.submit(std::move(parts)))
    {
      ctx->duckdb_trans_rollback(error_msg);
      return 1;
    }
    ctx->set_batch_state(myduck::BatchState::UNDEFINED);
    return 0;
  }
  if (duckdb_par_barrier(thd, ctx, false))
  {
    ctx->duckdb_trans_rollback(error_msg);
    return 1;
  }
  return -1;
}

static void duckdb_report_trx_error(int code, const std::string &msg)
{
  if (msg.find("Conflict on") != std::string::npos ||
      msg.find("TransactionContext Error") != std::string::npos)
  {
    my_error(ER_LOCK_DEADLOCK, MYF(0));
    return;
  }
  my_error(ER_GET_ERRMSG, MYF(0), code, msg.c_str(), "DuckDB");
}

static bool duckdb_strict_apply_missing(THD *thd, uint64_t missing_rows)
{
  if (!missing_rows || !myduck::thd_is_replication_applier(thd) ||
      slave_exec_mode_options != SLAVE_EXEC_MODE_STRICT)
    return false;
  my_error(ER_KEY_NOT_FOUND, MYF(0), "DuckDB table");
  return true;
}

static bool duckdb_txn_doomed(THD *thd)
{
  if (!get_duckdb_context(thd)->txn_doomed)
    return false;
  my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC,
           "an earlier statement of this transaction changed rows and failed, "
           "the changes cannot be undone: ROLLBACK the transaction",
           "DuckDB");
  return true;
}

static bool duckdb_refuse_doomed_commit(THD *thd)
{
  if (!duckdb_txn_doomed(thd))
    return false;
  std::string error_msg;
  get_duckdb_context(thd)->duckdb_trans_rollback(error_msg);
  return true;
}

#if MYSQL_VERSION_ID >= 110800
static int duckdb_prepare(THD *thd, bool all)
#else
static int duckdb_prepare(handlerton *hton, THD *thd, bool all)
#endif
{
  if (all && duckdb_refuse_doomed_commit(thd))
    return 1;
  if (all || !thd_test_options(thd, OPTION_NOT_AUTOCOMMIT | OPTION_BEGIN))
  {
    std::string error_msg;
    uint64_t missing_rows= 0;
    auto *ctx= get_duckdb_context(thd);
    if (par_grouping(thd) && duckdb_par_barrier(thd, ctx, false))
      return 1;
    if (duckdb_applier_flush(thd, ctx, error_msg, &missing_rows))
    {
      duckdb_report_trx_error(HA_DUCKDB_APPEND_ERROR, error_msg);
      return 1;
    }
    if (duckdb_strict_apply_missing(thd, missing_rows))
      return 1;
  }
  return 0;
}

static void push_duckdb_query_error(const std::string &err)
{
  if (err.find("Parser Error") != std::string::npos ||
      err.find("syntax error") != std::string::npos)
  {
    my_error(ER_PARSE_ERROR, MYF(0), err.c_str());
    return;
  }

  my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC, err.c_str(), "DuckDB");
}

#if MYSQL_VERSION_ID >= 110800
static int duckdb_commit(THD *thd, bool commit_trx)
#else
static int duckdb_commit(handlerton *hton, THD *thd, bool commit_trx)
#endif
{
  if (commit_trx && duckdb_refuse_doomed_commit(thd))
    return 1;
  if (commit_trx ||
      (!thd_test_options(thd, OPTION_NOT_AUTOCOMMIT | OPTION_BEGIN)))
  {
    srv_duckdb_status.duckdb_commit++;

    std::string error_msg;
    auto *ctx= get_duckdb_context(thd);

    if (par_grouping(thd))
    {
      int r= duckdb_par_commit(thd, ctx);
      if (r >= 0)
        return r;
    }

    if (apply_track_position && myduck::thd_is_replication_applier(thd) &&
        opt_slave_parallel_threads == 0)
    {
      myduck::thd_applier_gtid(thd, &ctx->pos_domain, &ctx->pos_server,
                               &ctx->pos_seq);
      ctx->pos_valid= true;
    }

    std::vector<std::string> gtid_tables;
    if (myduck::thd_is_replication_applier(thd) &&
        opt_slave_parallel_threads == 0)
      ctx->collect_gtid_pos_tables(gtid_tables);

    /* Safety net: flush if prepare() was not called (no 2PC).
       This is a no-op when appenders were already flushed. */
    uint64_t missing_rows= 0;
    if (duckdb_applier_flush(thd, ctx, error_msg, &missing_rows))
    {
      duckdb_report_trx_error(HA_DUCKDB_APPEND_ERROR, error_msg);
      ctx->duckdb_trans_rollback(error_msg);
      return 1;
    }
    if (duckdb_strict_apply_missing(thd, missing_rows))
    {
      ctx->duckdb_trans_rollback(error_msg);
      return 1;
    }

    if (!gtid_tables.empty())
    {
      ctx->gtid_rows_since_prune++;
      if (ctx->gtid_rows_since_prune >= 1000)
      {
        ctx->gtid_rows_since_prune= 0;
        if (ctx->prune_gtid_pos_tables(gtid_tables, error_msg))
        {
          duckdb_report_trx_error(HA_ERR_GENERIC, error_msg);
          ctx->duckdb_trans_rollback(error_msg);
          return 1;
        }
      }
    }

    if (ctx->write_apply_pos(error_msg))
    {
      duckdb_report_trx_error(HA_ERR_GENERIC, error_msg);
      ctx->duckdb_trans_rollback(error_msg);
      return 1;
    }

    if (ctx->duckdb_trans_commit(error_msg))
    {
      duckdb_report_trx_error(HA_ERR_GENERIC, error_msg);
      ctx->duckdb_trans_rollback(error_msg);
      apply_holders_release(thd, ctx);
      return 1;
    }
    ctx->txn_direct= false;
    apply_holders_release(thd, ctx);
  }
  else
    get_duckdb_context(thd)->stmt_end();
  return 0;
}

#if MYSQL_VERSION_ID >= 110800
static int duckdb_rollback(THD *thd, bool rollback_trx)
#else
static int duckdb_rollback(handlerton *hton, THD *thd, bool rollback_trx)
#endif
{
  if (rollback_trx ||
      !thd_test_options(thd, OPTION_NOT_AUTOCOMMIT | OPTION_BEGIN))
  {
    srv_duckdb_status.duckdb_rollback++;

    std::string error_msg;
    auto *ctx= get_duckdb_context(thd);
    ctx->txn_direct= false;
    if (ctx->duckdb_trans_rollback(error_msg))
    {
      apply_holders_release(thd, ctx);
      my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC, error_msg.c_str(), "DuckDB");
      return 1;
    }
    apply_holders_release(thd, ctx);
  }
  else if (!myduck::thd_is_replication_applier(thd))
  {
    auto *ctx= get_duckdb_context(thd);
    if (ctx->stmt_rollback())
      ctx->txn_doomed= true;
  }
  return 0;
}

/* XAER_NOTA ("unknown XID") of the X/Open XA spec; the server headers
   do not define it. */
static constexpr int DUCKDB_XAER_NOTA= -4;

/*
  XA recovery hooks.  prepare() only flushes buffered DML into the open
  DuckDB transaction so that errors surface before the binlog is written;
  nothing prepared survives a restart, and explicit XA is refused
  (reject_xa_if_active()), so there is never an in-doubt DuckDB
  transaction to report or resolve.

  They are still required: with the binlog on, a DuckDB write commits
  through 2PC with an XID, and the server counts the read-write
  participants that have recover() when it writes the GTID event.  A
  DuckDB-only transaction would count zero, which trips an assertion in
  debug servers and wraps the engine count in the event in release ones.

  Because prepare() is not durable, a crash between the binlog write and
  the DuckDB commit loses the DuckDB part of a binlogged transaction, and
  semisync-replica binlog truncation cannot protect it either; registering
  these hooks does not change that.
*/
#if MYSQL_VERSION_ID >= 110800
static int duckdb_recover(XID *, uint)
#else
static int duckdb_recover(handlerton *, XID *, uint)
#endif
{
  return 0;
}

#if MYSQL_VERSION_ID >= 110800
static int duckdb_commit_or_rollback_by_xid(XID *)
#else
static int duckdb_commit_or_rollback_by_xid(handlerton *, XID *)
#endif
{
  return DUCKDB_XAER_NOTA;
}

#if MYSQL_VERSION_ID >= 110800
static int duckdb_close_connection(THD *thd)
#else
static int duckdb_close_connection(handlerton *hton, THD *thd)
#endif
{
  auto *ctx= static_cast<myduck::DuckdbThdContext *>(
      thd_get_ha_data(thd, duckdb_hton));
  if (ctx)
  {
    /* Unpublish first: duckdb_kill_query() reads it under LOCK_thd_data. */
    thd_set_ha_data(thd, duckdb_hton, nullptr);
    apply_holders_release(thd, ctx);
    delete ctx;
  }
  return 0;
}

static void duckdb_kill_query(handlerton *, THD *thd, enum thd_kill_levels)
{
  auto *ctx= static_cast<myduck::DuckdbThdContext *>(
      thd_get_ha_data(thd, duckdb_hton));
  if (ctx)
    ctx->interrupt();
}

static int duckdb_register_trx(THD *thd)
{
  if (thd_test_options(thd, OPTION_NOT_AUTOCOMMIT | OPTION_BEGIN) &&
      duckdb_txn_doomed(thd))
    return HA_ERR_GENERIC;
  if (apply_group_lost.load() && myduck::thd_is_replication_applier(thd))
  {
    if (apply_writer.failed())
    {
      apply_writer.report();
      return HA_ERR_GENERIC;
    }
    my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC,
             "grouped applied transactions were discarded earlier; restart "
             "the server, see the error log",
             "DuckDB");
    return HA_ERR_GENERIC;
  }
  auto *ctx= get_duckdb_context(thd);
  bool par= par_grouping(thd);
  ctx->set_log_ops(par);
  ctx->pre_flush= par ? duckdb_par_pre_flush : nullptr;
  ctx->pre_flush_thd= thd;
  ctx->force_mixed= par;
  std::string error_msg;
  if (ctx->duckdb_trans_begin(error_msg))
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC, error_msg.c_str(),
             "DuckDB");
    return HA_ERR_GENERIC;
  }

  trans_register_ha(thd, false, duckdb_hton, 0);

  if (thd_test_options(thd, OPTION_NOT_AUTOCOMMIT | OPTION_BEGIN))
    trans_register_ha(thd, true, duckdb_hton, 0);

  return 0;
}

static int duckdb_group_barrier(THD *thd, bool)
{
  if (par_grouping(thd))
    return duckdb_par_barrier(thd, get_duckdb_context(thd), true);
  return 0;
}

static void duckdb_drop_database(handlerton *hton, char *path)
{
  THD *thd= current_thd;
  DBUG_ENTER("duckdb_drop_database");

  Databasename db(path);

  std::string query= "DROP SCHEMA IF EXISTS " + quote_duckdb_identifier(db.name);

  if (duckdb_register_trx(thd) || duckdb_group_barrier(thd, true))
    DBUG_VOID_RETURN;
  auto *ctx= get_duckdb_context(thd);
  auto query_result= myduck::duckdb_query(ctx->get_connection(), query);
  DBUG_VOID_RETURN;
}

/* ----- Handlerton init ----- */

static int duckdb_init_func(void *p)
{
  DBUG_ENTER("duckdb_init_func");

  duckdb_hton= (handlerton *) p;
  duckdb_hton->db_type= DB_TYPE_AUTOASSIGN;
  duckdb_hton->create= duckdb_create_handler;
  duckdb_hton->flags= HTON_TEMPORARY_NOT_SUPPORTED | HTON_NO_PARTITION;
  if (two_phase_commit)
    duckdb_hton->prepare= duckdb_prepare;
  else
    duckdb_hton->prepare= nullptr;
  duckdb_hton->commit= duckdb_commit;
  duckdb_hton->rollback= duckdb_rollback;
  duckdb_hton->recover= duckdb_recover;
  duckdb_hton->commit_by_xid= duckdb_commit_or_rollback_by_xid;
  duckdb_hton->rollback_by_xid= duckdb_commit_or_rollback_by_xid;
  duckdb_hton->close_connection= duckdb_close_connection;
  duckdb_hton->kill_query= duckdb_kill_query;
  duckdb_hton->drop_database= duckdb_drop_database;

  duckdb_hton->create_select= create_duckdb_select_handler;
  duckdb_hton->create_unit= create_duckdb_unit_handler;

  if (myduck::DuckdbManager::CreateInstance())
  {
    sql_print_error("DuckDB: failed to create DuckdbManager instance");
    DBUG_RETURN(1);
  }

  quack_init(duckdb_hton);

  sql_print_information("DuckDB storage engine initialized");
  DBUG_RETURN(0);
}

static int duckdb_deinit_func(void *p)
{
  DBUG_ENTER("duckdb_deinit_func");
  quack_stop();
  apply_writer.shutdown();
  myduck::DuckdbManager::Cleanup();
  DBUG_RETURN(0);
}

/* ----- Share management ----- */

Duckdb_share::Duckdb_share()
{
  thr_lock_init(&lock);
  mysql_mutex_init(PSI_INSTRUMENT_ME, &autoinc_refill_mutex,
                   MY_MUTEX_INIT_FAST);
}

Duckdb_share *ha_duckdb::get_share()
{
  Duckdb_share *tmp_share;
  DBUG_ENTER("ha_duckdb::get_share()");

  lock_shared_ha_data();
  if (!(tmp_share= static_cast<Duckdb_share *>(get_ha_share_ptr())))
  {
    tmp_share= new Duckdb_share;
    if (!tmp_share)
      goto err;
    set_ha_share_ptr(static_cast<Handler_share *>(tmp_share));
  }
err:
  unlock_shared_ha_data();
  DBUG_RETURN(tmp_share);
}

/* ----- Handler creation ----- */

static handler *duckdb_create_handler(handlerton *hton, TABLE_SHARE *table,
                                      MEM_ROOT *mem_root)
{
  return new (mem_root) ha_duckdb(hton, table);
}

ha_duckdb::ha_duckdb(handlerton *hton, TABLE_SHARE *table_arg)
    : handler(hton, table_arg)
{
  my_bitmap_init(&m_blob_map, nullptr, MAX_FIELDS);
}

ha_duckdb::~ha_duckdb() { my_bitmap_free(&m_blob_map); }

/* ----- Basic handler methods ----- */

int ha_duckdb::open(const char *, int, uint)
{
  DBUG_ENTER("ha_duckdb::open");

  if (!(share= get_share()))
    DBUG_RETURN(1);
  thr_lock_data_init(&share->lock, &lock, nullptr);
  if (table_share->primary_key != MAX_KEY)
    ref_length= table_share->key_info[table_share->primary_key].key_length;

  DBUG_RETURN(0);
}

int ha_duckdb::close(void)
{
  DBUG_ENTER("ha_duckdb::close");
  DBUG_RETURN(0);
}

/* ----- DML helpers ----- */

static int execute_dml(THD *thd, DMLConvertor *convertor)
{
  if (convertor->check())
    return HA_DUCKDB_DML_ERROR;

  if (duckdb_group_barrier(thd, false))
    return HA_DUCKDB_DML_ERROR;
  auto query= convertor->translate();
  auto *ctx= get_duckdb_context(thd);
  auto query_result= myduck::duckdb_query(ctx->get_connection(), query);

  if (query_result->HasError())
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_DML_ERROR, query_result->GetError().c_str(), "DuckDB");
    return HA_DUCKDB_DML_ERROR;
  }

  return 0;
}

/* check whether field is modified */
static bool calc_field_difference(const uchar *old_row, const uchar *new_row,
                                  TABLE *table, Field *field)
{
  ulong o_len;
  ulong n_len;
  const uchar *o_ptr;
  const uchar *n_ptr;

  o_ptr= (const uchar *) old_row + field->offset(table->record[0]);
  n_ptr= (const uchar *) new_row + field->offset(table->record[0]);

  o_len= n_len= field->pack_length();

  switch (field->type())
  {
  case MYSQL_TYPE_VARCHAR:
    o_ptr= row_mysql_read_true_varchar(
        &o_len, o_ptr, (ulong) ((Field_varstring *) field)->length_bytes);
    n_ptr= row_mysql_read_true_varchar(
        &n_len, n_ptr, (ulong) ((Field_varstring *) field)->length_bytes);
    break;
  case MYSQL_TYPE_GEOMETRY:
  case MYSQL_TYPE_TINY_BLOB:
  case MYSQL_TYPE_MEDIUM_BLOB:
  case MYSQL_TYPE_BLOB:
  case MYSQL_TYPE_LONG_BLOB:
    o_ptr= row_mysql_read_blob_ref(&o_len, o_ptr, o_len);
    n_ptr= row_mysql_read_blob_ref(&n_len, n_ptr, n_len);
    break;
  default:;
  }

  if (field->real_maybe_null())
  {
    if (field->is_null_in_record(old_row))
      o_len= ~0U;
    if (field->is_null_in_record(new_row))
      n_len= ~0U;
  }

  return o_len != n_len ||
         (o_len != ~0U && o_len != 0 && 0 != memcmp(o_ptr, n_ptr, o_len));
}

/* calculate row difference, set bit for modified columns in table->tmp_set */
static bool calc_row_difference(const uchar *old_row, const uchar *new_row,
                                TABLE *table)
{
  bool res= false;
  bitmap_clear_all(&table->tmp_set);

  for (uint i= 0; i < table->s->fields; i++)
  {
    Field *field= table->field[i];
    if (calc_field_difference(old_row, new_row, table, field))
    {
      bitmap_set_bit(&table->tmp_set, field->field_index);
      res= true;
    }
  }
  return res;
}

/* check whether PK is modified */
static bool calc_pk_difference(const uchar *old_row, const uchar *new_row,
                               TABLE *table) __attribute__((unused));
static bool calc_pk_difference(const uchar *old_row, const uchar *new_row,
                               TABLE *table)
{
  KEY *key_info= table->key_info;
  if (!key_info)
    return false;

  KEY_PART_INFO *key_part= table->key_info->key_part;
  for (uint j= 0; j < key_info->user_defined_key_parts; j++, key_part++)
  {
    if (calc_field_difference(old_row, new_row, table, key_part->field))
      return true;
  }
  return false;
}

static int get_batch_state(THD *thd, bool insert_only,
                           myduck::BatchState *batch_state)
{
  auto *ctx= get_duckdb_context(thd);
  *batch_state= ctx->get_batch_state();

  if (*batch_state == myduck::BatchState::IN_INSERT_ONLY_BATCH &&
      !insert_only)
  {
    ctx->txn_direct= true;
    std::string error_msg;
    if (ctx->flush_appenders(error_msg))
    {
      my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_APPEND_ERROR,
               error_msg.c_str(), "DuckDB");
      return HA_DUCKDB_APPEND_ERROR;
    }
    *batch_state= myduck::BatchState::UNDEFINED;
  }

  if (*batch_state == myduck::BatchState::UNDEFINED)
  {
    if (!dml_in_batch)
      *batch_state= myduck::BatchState::NOT_IN_BATCH;
    else if (insert_only && !ctx->force_mixed)
      *batch_state= myduck::BatchState::IN_INSERT_ONLY_BATCH;
    else
      *batch_state= myduck::BatchState::IN_MIX_BATCH;
    ctx->set_batch_state(*batch_state);
  }
  return 0;
}

/* Build duckdb type map of blob type */
static void build_duckdb_blob_map(Field **field_list, MY_BITMAP *map)
{
  for (Field **f_ptr= field_list; *f_ptr != nullptr; f_ptr++)
  {
    Field *field= *f_ptr;
    enum_field_types type= field->real_type();

    if (type == MYSQL_TYPE_SET || type == MYSQL_TYPE_ENUM ||
        type == MYSQL_TYPE_BIT || type == MYSQL_TYPE_GEOMETRY ||
        type == MYSQL_TYPE_VARCHAR || type == MYSQL_TYPE_STRING ||
        type == MYSQL_TYPE_TINY_BLOB || type == MYSQL_TYPE_BLOB ||
        type == MYSQL_TYPE_MEDIUM_BLOB || type == MYSQL_TYPE_LONG_BLOB)
    {
      if (FieldConvertor::convert_type(field) == "BLOB")
        bitmap_set_bit(map, field->field_index);
    }
  }
}

/* ----- Unique key checks ----- */

static bool key_checkable(const KEY *key)
{
  if (!(key->flags & HA_NOSAME) || key->algorithm == HA_KEY_ALG_LONG_HASH)
    return false;
  for (uint i= 0; i < key->user_defined_key_parts; i++)
  {
    const KEY_PART_INFO &kp= key->key_part[i];
    if (!kp.field || kp.length < kp.field->key_length())
      return false;
  }
  return true;
}

static bool key_has_null(const KEY *key, const uchar *rec)
{
  for (uint i= 0; i < key->user_defined_key_parts; i++)
  {
    Field *f= key->key_part[i].field;
    if (f->real_maybe_null() && f->is_null_in_record(rec))
      return true;
  }
  return false;
}

static bool key_has_string(const KEY *key)
{
  for (uint i= 0; i < key->user_defined_key_parts; i++)
    if (key->key_part[i].field->cmp_type() == STRING_RESULT)
      return true;
  return false;
}

static bool key_differs(TABLE *table, const KEY *key, const uchar *a,
                        const uchar *b)
{
  for (uint i= 0; i < key->user_defined_key_parts; i++)
    if (calc_field_difference(a, b, table, key->key_part[i].field))
      return true;
  return false;
}

static bool table_has_rowid_column(TABLE *table)
{
  for (uint i= 0; i < table->s->fields; i++)
    if (!strcasecmp(table->field[i]->field_name.str,
                       "rowid"))
      return true;
  return false;
}

std::string ha_duckdb::qualified_name() const
{
  DatabaseTableNames dt(table->s->normalized_path.str);
  return quote_duckdb_identifier(dt.db_name) + "." +
         quote_duckdb_identifier(dt.table_name);
}

std::string ha_duckdb::key_condition(const KEY *key, const uchar *rec) const
{
  my_ptrdiff_t diff= rec - table->record[0];
  char buf[256];
  String s(buf, sizeof(buf), &my_charset_bin);
  s.length(0);
  s.append('(');
  for (uint i= 0; i < key->user_defined_key_parts; i++)
  {
    Field *f= key->key_part[i].field;
    if (i)
      s.append(STRING_WITH_LEN(" AND "));
    std::string col=
        quote_duckdb_identifier(f->field_name.str, f->field_name.length);
    s.append(col.data(), col.size());
    s.append(STRING_WITH_LEN(" = "));
    f->move_field_offset(diff);
    append_field_value_to_sql(s, f);
    f->move_field_offset(-diff);
  }
  s.append(')');
  return std::string(s.ptr(), s.length());
}

bool ha_duckdb::unique_checks_needed()
{
  if (m_checks_needed >= 0)
    return m_checks_needed;
  m_checks_needed= 0;
  bool any= false;
  for (uint k= 0; k < table->s->keys && !any; k++)
    any= key_checkable(table->key_info + k);
  if (!any)
    return false;
  if (table->s->db.length == 5 && !memcmp(table->s->db.str, "mysql", 5))
    return false;
  if (myduck::thd_is_row_injection(ha_thd()) && applier_idempotent())
    return false;
  m_checks_needed= 1;
  return true;
}

bool ha_duckdb::pk_bound_usable()
{
  if (m_pk_usable >= 0)
    return m_pk_usable;
  m_pk_usable= 0;
  uint pk= table->s->primary_key;
  if (pk == MAX_KEY || table->key_info[pk].user_defined_key_parts != 1)
    return false;
  switch (table->key_info[pk].key_part[0].field->real_type())
  {
  case MYSQL_TYPE_TINY:
  case MYSQL_TYPE_SHORT:
  case MYSQL_TYPE_INT24:
  case MYSQL_TYPE_LONG:
  case MYSQL_TYPE_LONGLONG:
    m_pk_usable= 1;
    return true;
  default:
    return false;
  }
}

longlong ha_duckdb::pk_value(const uchar *rec) const
{
  Field *f= table->key_info[table->s->primary_key].key_part[0].field;
  my_ptrdiff_t diff= rec - table->record[0];
  f->move_field_offset(diff);
  longlong v= f->val_int();
  bool wraps= f->is_unsigned() && v < 0;
  f->move_field_offset(-diff);
  return wraps ? LONGLONG_MAX : v;
}

static std::string key_filter_prefix(const char *path);

struct Pk_bound
{
  std::atomic<longlong> max{LONGLONG_MIN};
  std::atomic<uint64_t> epoch{0};
};

static std::mutex pk_bounds_mutex;
static std::unordered_map<std::string, std::shared_ptr<Pk_bound>> pk_bounds;

static void pk_bounds_forget(const char *path)
{
  std::string prefix= key_filter_prefix(path);
  std::lock_guard<std::mutex> g(pk_bounds_mutex);
  for (auto it= pk_bounds.begin(); it != pk_bounds.end();)
  {
    if (it->first != prefix)
    {
      ++it;
      continue;
    }
    it->second->max= LONGLONG_MIN;
    it->second->epoch= 0;
    it= pk_bounds.erase(it);
  }
}

Pk_bound *ha_duckdb::pk_bound()
{
  if (!m_pk_bound)
  {
    std::string name= key_filter_prefix(table->s->normalized_path.str);
    std::lock_guard<std::mutex> g(pk_bounds_mutex);
    auto &slot= pk_bounds[name];
    if (!slot)
      slot= std::make_shared<Pk_bound>();
    m_pk_bound= slot;
  }
  return m_pk_bound.get();
}

void ha_duckdb::raise_pk_bound(const uchar *rec)
{
  if (!pk_bound_usable())
    return;
  longlong v= m_pk_cached ? m_pk_cached_value : pk_value(rec);
  m_pk_cached= false;
  Pk_bound *bound= pk_bound();
  longlong cur= bound->max.load();
  while (v > cur && !bound->max.compare_exchange_weak(cur, v))
  {
  }
}

duckdb::Connection *
ha_duckdb::catalog_connection(std::shared_ptr<duckdb::Connection> &fresh)
{
  fresh= myduck::DuckdbManager::CreateConnection();
  if (m_private < 0)
  {
    auto r= myduck::duckdb_query(*fresh, "SELECT 1 FROM " + qualified_name() +
                                             " LIMIT 0");
    m_private= r->HasError() ? 1 : 0;
  }
  if (!m_private)
    return fresh.get();
  return &get_duckdb_context(ha_thd())->get_connection();
}

bool ha_duckdb::pk_above_bound(const uchar *rec)
{
  if (!pk_bound_usable())
    return false;
  uint64_t epoch= myduck::external_write_epoch.load();
  Pk_bound *bound= pk_bound();
  if (bound->epoch.load() != epoch)
  {
    if (m_pk_bound_failed)
      return false;
    Field *f= table->key_info[table->s->primary_key].key_part[0].field;
    std::string col=
        quote_duckdb_identifier(f->field_name.str, f->field_name.length);
    std::string query= "SELECT max(" + col + ") FROM " + qualified_name();
    std::shared_ptr<duckdb::Connection> fresh;
    auto result= myduck::duckdb_query(*catalog_connection(fresh), query);
    if (result->HasError() || !result->RowCount())
    {
      m_pk_bound_failed= true;
      return false;
    }
    duckdb::Value m= result->Collection().GetValue(0, 0);
    if (!m.IsNull())
    {
      longlong v= LONGLONG_MAX;
      if (m.type().id() != duckdb::LogicalTypeId::UBIGINT)
        v= m.GetValue<int64_t>();
      else if (m.GetValue<uint64_t>() <= (uint64_t) LONGLONG_MAX)
        v= (longlong) m.GetValue<uint64_t>();
      longlong cur= bound->max.load();
      while (v > cur && !bound->max.compare_exchange_weak(cur, v))
      {
      }
    }
    bound->epoch.store(epoch);
  }
  longlong v= pk_value(rec);
  m_pk_cached= rec == table->record[0];
  m_pk_cached_value= v;
  return v != LONGLONG_MAX && v > bound->max.load();
}

struct Key_filter
{
  struct Layer
  {
    std::unique_ptr<std::atomic<uint64_t>[]> words;
    uint64_t mask;
    uint64_t cap;
    std::atomic<uint64_t> keys{0};
  };
  std::string signature;
  std::shared_mutex lock;
  std::vector<std::unique_ptr<Key_filter::Layer>> layers;
  std::atomic<bool> usable{true};
  std::atomic<bool> scanned{false};
  std::atomic<bool> collecting{false};
  std::atomic<int> unbuffered{0};
  std::atomic<int> committing{0};
  std::atomic<uint64_t> epoch{0};
  std::mutex scan_mtx;
};

static const size_t key_filter_buffer_max= 1U << 16;

static const uint64_t key_filter_min_keys= 1ULL << 16;
static const uint64_t key_filter_max_keys= 1ULL << 26;
static const uint64_t key_filter_max_bytes= 512ULL << 20;
static std::atomic<uint64_t> key_filter_bytes{0};
static std::mutex key_filters_mutex;
static std::unordered_map<std::string, std::shared_ptr<Key_filter>>
    key_filters;

static uint64_t key_filter_mix(uint64_t x)
{
  x+= 0x9e3779b97f4a7c15ULL;
  x= (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
  x= (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
  return x ^ (x >> 31);
}

static uint64_t key_filter_bits(uint64_t x)
{
  return (1ULL << ((x >> 34) & 63)) | (1ULL << ((x >> 40) & 63)) |
         (1ULL << ((x >> 46) & 63)) | (1ULL << ((x >> 52) & 63)) |
         (1ULL << ((x >> 58) & 63));
}

static void key_filter_free(Key_filter *kf)
{
  for (auto &l : kf->layers)
    key_filter_bytes-= l->cap * 2;
  kf->layers.clear();
}

static Key_filter::Layer *key_filter_add_layer(Key_filter *kf, uint64_t keys)
{
  uint64_t cap= key_filter_min_keys;
  while (cap < keys)
    cap<<= 1;
  uint64_t total= cap;
  for (auto &l : kf->layers)
    total+= l->cap;
  if (total > key_filter_max_keys ||
      key_filter_bytes.fetch_add(cap * 2) + cap * 2 > key_filter_max_bytes)
  {
    key_filter_bytes-= cap * 2;
    kf->usable= false;
    key_filter_free(kf);
    return nullptr;
  }
  auto l= std::make_unique<Key_filter::Layer>();
  l->words.reset(new std::atomic<uint64_t>[cap / 4]());
  l->mask= cap / 4 - 1;
  l->cap= cap;
  kf->layers.push_back(std::move(l));
  return kf->layers.back().get();
}

static void key_filter_insert(Key_filter *kf, uint64_t x)
{
  {
    std::shared_lock<std::shared_mutex> g(kf->lock);
    if (kf->layers.empty())
      return;
    Key_filter::Layer *l= kf->layers.back().get();
    l->words[x & l->mask].fetch_or(key_filter_bits(x),
                                   std::memory_order_relaxed);
    if (++l->keys <= l->cap)
      return;
  }
  std::unique_lock<std::shared_mutex> g(kf->lock);
  if (!kf->layers.empty() && kf->layers.back()->keys > kf->layers.back()->cap)
    key_filter_add_layer(kf, kf->layers.back()->cap * 2);
}

static bool key_filter_may_contain(Key_filter *kf, uint64_t x)
{
  uint64_t bits= key_filter_bits(x);
  std::shared_lock<std::shared_mutex> g(kf->lock);
  if (!kf->usable || kf->layers.empty())
    return true;
  for (auto &l : kf->layers)
    if ((l->words[x & l->mask].load(std::memory_order_relaxed) & bits) == bits)
      return true;
  return false;
}

struct Key_filter_txn : myduck::DuckdbThdContext::KeyHook
{
  std::shared_ptr<Key_filter> kf;
  std::vector<uint64_t> hashes;
  bool unbuffered= false;
  bool committing= false;

  void merge()
  {
    for (uint64_t x : hashes)
      key_filter_insert(kf.get(), x);
    hashes.clear();
    hashes.shrink_to_fit();
  }

  void before_commit() override
  {
    if (unbuffered)
      return;
    {
      std::shared_lock<std::shared_mutex> lk(kf->lock);
      if (!kf->collecting)
      {
        kf->committing++;
        committing= true;
        hashes.clear();
        return;
      }
    }
    merge();
  }

  void after_end(bool) override
  {
    if (committing)
      kf->committing--;
    if (unbuffered)
      kf->unbuffered--;
    committing= false;
    unbuffered= false;
  }
};

static void key_filter_disable(Key_filter *kf)
{
  std::unique_lock<std::shared_mutex> g(kf->lock);
  kf->usable= false;
  key_filter_free(kf);
}

static std::string key_filter_prefix(const char *path)
{
  DatabaseTableNames dt(path);
  return dt.db_name + '\0' + dt.table_name + '\0';
}

static void key_filters_forget(const char *path, bool reset)
{
  pk_bounds_forget(path);
  std::string prefix= key_filter_prefix(path);
  std::lock_guard<std::mutex> g(key_filters_mutex);
  for (auto it= key_filters.begin(); it != key_filters.end();)
  {
    if (it->first.compare(0, prefix.size(), prefix))
    {
      ++it;
      continue;
    }
    if (!reset)
    {
      it= key_filters.erase(it);
      continue;
    }
    Key_filter *kf= it->second.get();
    std::unique_lock<std::shared_mutex> lk(kf->lock);
    key_filter_free(kf);
    kf->usable= true;
    kf->scanned= false;
    kf->collecting= false;
    kf->epoch= 0;
    key_filter_add_layer(kf, key_filter_min_keys);
    ++it;
  }
}

static bool key_filter_field(Field *f)
{
  switch (f->real_type())
  {
  case MYSQL_TYPE_TINY:
  case MYSQL_TYPE_SHORT:
  case MYSQL_TYPE_INT24:
  case MYSQL_TYPE_LONG:
  case MYSQL_TYPE_LONGLONG:
    return true;
  case MYSQL_TYPE_NEWDECIMAL:
    return static_cast<Field_new_decimal *>(f)->precision <= 38;
  case MYSQL_TYPE_VARCHAR:
    return f->type_handler() == &type_handler_varchar;
  case MYSQL_TYPE_STRING:
    return f->type_handler() == &type_handler_string;
  default:
    return false;
  }
}

static uint64_t key_filter_hash(TABLE *table, const KEY *key, const uchar *rec)
{
  my_ptrdiff_t diff= rec - table->record[0];
  MY_BITMAP *old_map= dbug_tmp_use_all_columns(table, &table->read_set);
  uint64_t h= 0;
  for (uint i= 0; i < key->user_defined_key_parts; i++)
  {
    Field *f= key->key_part[i].field;
    f->move_field_offset(diff);
    if (f->cmp_type() == STRING_RESULT)
    {
      CHARSET_INFO *cs= f->charset();
      const uchar *data= f->ptr;
      size_t len= f->pack_length();
      if (f->real_type() == MYSQL_TYPE_VARCHAR)
      {
        uint lb= static_cast<Field_varstring *>(f)->length_bytes;
        len= lb == 1 ? (size_t) *data : (size_t) uint2korr(data);
        data+= lb;
      }
      else
        len= cs->cset->lengthsp(cs, (const char *) data, len);
      ulong nr1= 1, nr2= 4;
      cs->coll->hash_sort(cs, data, len, &nr1, &nr2);
      h= key_filter_mix(h ^ nr1);
      h= key_filter_mix(h ^ nr2);
    }
    else
    {
      uint len= f->pack_length();
      for (uint off= 0; off < len; off+= 8)
      {
        uint64_t chunk= 0;
        memcpy(&chunk, f->ptr + off, MY_MIN(8U, len - off));
        h= key_filter_mix(h ^ chunk ^ ((uint64_t) off << 56));
      }
    }
    f->move_field_offset(-diff);
  }
  dbug_tmp_restore_column_map(&table->read_set, old_map);
  return h;
}

Key_filter *ha_duckdb::key_filter(uint keynr)
{
  if (m_filters.size() != table->s->keys)
    m_filters.assign(table->s->keys, nullptr);
  if (m_filters[keynr])
    return m_filters[keynr].get();
  const KEY *key= table->key_info + keynr;
  if (!key_checkable(key) ||
      (table->s->db.length == 5 && !memcmp(table->s->db.str, "mysql", 5)))
    return nullptr;
  std::string sig;
  for (uint i= 0; i < key->user_defined_key_parts; i++)
  {
    Field *f= key->key_part[i].field;
    if (!key_filter_field(f))
      return nullptr;
    sig.append(f->field_name.str, f->field_name.length);
    sig+= '\0';
    sig+= std::to_string(f->real_type()) + ',' +
          std::to_string(f->charset()->number) + ',' +
          std::to_string(f->pack_length()) + ',' +
          std::to_string(f->is_unsigned()) + ';';
  }
  std::string name= key_filter_prefix(table->s->normalized_path.str);
  name.append(key->name.str, key->name.length);
  std::lock_guard<std::mutex> g(key_filters_mutex);
  auto &slot= key_filters[name];
  if (!slot || slot->signature != sig)
  {
    auto kf= std::make_shared<Key_filter>();
    kf->signature= sig;
    key_filter_add_layer(kf.get(), key_filter_min_keys);
    slot= kf;
  }
  m_filters[keynr]= slot;
  return slot.get();
}

bool ha_duckdb::scan_key_filter(uint keynr, Key_filter *kf)
{
  std::unique_lock<std::mutex> g(kf->scan_mtx, std::try_to_lock);
  if (!g.owns_lock())
    return false;
  uint64_t epoch= myduck::external_write_epoch.load();
  if (kf->scanned && kf->epoch == epoch)
    return true;
  if (!kf->collecting)
  {
    std::unique_lock<std::shared_mutex> lk(kf->lock);
    if (kf->unbuffered > 0 || kf->committing > 0)
      return false;
    kf->collecting= true;
  }
  const KEY *key= table->key_info + keynr;
  std::shared_ptr<duckdb::Connection> fresh;
  duckdb::Connection *conn= catalog_connection(fresh);
  std::string t= qualified_name();
  auto count= myduck::duckdb_query(*conn, "SELECT count(*) FROM " + t);
  if (count->HasError() || !count->RowCount())
  {
    key_filter_disable(kf);
    return false;
  }
  uint64_t rows= count->Collection().GetValue(0, 0).GetValue<int64_t>();
  Key_filter::Layer *layer;
  {
    std::unique_lock<std::shared_mutex> lk(kf->lock);
    if (!kf->usable ||
        !(layer= key_filter_add_layer(kf, rows + rows / 2)))
      return false;
  }
  std::string cols;
  for (uint i= 0; i < key->user_defined_key_parts; i++)
  {
    Field *f= key->key_part[i].field;
    if (i)
      cols+= ", ";
    cols+= quote_duckdb_identifier(f->field_name.str, f->field_name.length);
  }
  std::unique_ptr<duckdb::QueryResult> result;
  try
  {
    if (m_private)
      result= conn->Query("SELECT " + cols + " FROM " + t);
    else
      result= conn->Submit("SELECT " + cols + " FROM " + t);
  }
  catch (std::exception &)
  {
  }
  if (!result || result->HasError())
  {
    key_filter_disable(kf);
    return false;
  }
  THD *thd= ha_thd();
  std::vector<uchar> buf(table->s->rec_buff_length);
  my_ptrdiff_t diff= buf.data() - table->record[0];
  MY_BITMAP *old_map= dbug_tmp_use_all_columns(table, &table->write_set);
  bool ok= true;
  try
  {
    DuckdbChunkReader reader;
    while (auto chunk= result->Fetch())
    {
      if (!chunk->size())
        break;
      reader.reset(*chunk);
      std::shared_lock<std::shared_mutex> lk(kf->lock);
      if (!kf->usable)
      {
        ok= false;
        break;
      }
      for (size_t r= 0; r < chunk->size(); r++)
      {
        bool null= false;
        for (uint i= 0; i < key->user_defined_key_parts; i++)
        {
          Field *f= key->key_part[i].field;
          f->move_field_offset(diff);
          f->set_notnull();
          reader.store(f, i, r, thd);
          null|= f->is_null();
          f->move_field_offset(-diff);
        }
        if (null)
          continue;
        uint64_t x= key_filter_hash(table, key, buf.data());
        layer->words[x & layer->mask].fetch_or(key_filter_bits(x),
                                               std::memory_order_relaxed);
        layer->keys++;
      }
    }
  }
  catch (std::exception &)
  {
    ok= false;
  }
  dbug_tmp_restore_column_map(&table->write_set, old_map);
  if (!ok)
  {
    key_filter_disable(kf);
    return false;
  }
  kf->epoch= epoch;
  kf->scanned= true;
  return myduck::external_write_epoch.load() == epoch;
}

bool ha_duckdb::key_filter_absent(uint keynr, const uchar *rec)
{
  Key_filter *kf= key_filter(keynr);
  if (!kf || !kf->usable)
    return false;
  if ((!kf->scanned || kf->epoch != myduck::external_write_epoch.load()) &&
      !scan_key_filter(keynr, kf))
    return false;
  Key_filter_txn *own= key_filter_txn(keynr, false);
  if (own && own->unbuffered)
    return false;
  if (own && !own->hashes.empty())
    own->merge();
  return !key_filter_may_contain(
      kf, key_filter_hash(table, table->key_info + keynr, rec));
}

Key_filter_txn *ha_duckdb::key_filter_txn(uint keynr, bool create)
{
  auto *ctx= get_duckdb_context(ha_thd());
  if (m_key_txns.size() != table->s->keys ||
      m_key_txn_gen != ctx->key_hook_generation())
  {
    m_key_txns.assign(table->s->keys, nullptr);
    m_key_txn_gen= ctx->key_hook_generation();
  }
  if (m_key_txns[keynr])
    return m_key_txns[keynr];
  std::shared_ptr<Key_filter> &kf= m_filters[keynr];
  auto *hook= static_cast<Key_filter_txn *>(ctx->key_hook(kf.get()));
  if (!hook && create)
  {
    auto h= std::make_unique<Key_filter_txn>();
    h->kf= kf;
    hook= static_cast<Key_filter_txn *>(ctx->add_key_hook(kf.get(),
                                                          std::move(h)));
  }
  m_key_txns[keynr]= hook;
  return hook;
}

void ha_duckdb::key_filter_add(const uchar *rec, const uchar *old_rec)
{
  for (uint k= 0; k < table->s->keys; k++)
  {
    const KEY *key= table->key_info + k;
    Key_filter *kf= key_filter(k);
    if (!kf || !kf->usable || key_has_null(key, rec) ||
        (old_rec && !key_differs(table, key, old_rec, rec)))
      continue;
    if (!kf->collecting)
    {
      Key_filter_txn *own= key_filter_txn(k, true);
      if (own->unbuffered)
        continue;
      if (own->hashes.size() < key_filter_buffer_max)
      {
        own->hashes.push_back(key_filter_hash(table, key, rec));
        continue;
      }
      {
        std::shared_lock<std::shared_mutex> lk(kf->lock);
        if (!kf->collecting)
        {
          kf->unbuffered++;
          own->unbuffered= true;
          own->hashes.clear();
          own->hashes.shrink_to_fit();
          continue;
        }
      }
      own->merge();
    }
    key_filter_insert(kf, key_filter_hash(table, key, rec));
  }
}

int ha_duckdb::find_key_row(const std::string &query, bool load_row,
                            bool *found)
{
  *found= false;
  auto *ctx= get_duckdb_context(ha_thd());
  if (par_grouping(ha_thd()) &&
      duckdb_par_barrier(ha_thd(), ctx, true))
    return HA_ERR_INTERNAL_ERROR;
  auto result= myduck::duckdb_query(ctx->get_connection(), query);
  if (result->HasError())
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_INTERNAL_ERROR,
             result->GetError().c_str(), "DuckDB");
    return HA_ERR_INTERNAL_ERROR;
  }
  try
  {
    auto chunk= result->Fetch();
    *found= chunk && chunk->size() > 0;
    if (*found && load_row)
    {
      init_row_reader();
      DuckdbChunkReader reader;
      reader.reset(*chunk);
      bool saved_proj_active= m_proj_active;
      m_proj_active= false;
      try
      {
        store_chunk_row(table->record[0], *chunk, reader, 0, false);
      }
      catch (...)
      {
        m_proj_active= saved_proj_active;
        throw;
      }
      m_proj_active= saved_proj_active;
    }
  }
  catch (std::exception &ex)
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_INTERNAL_ERROR, ex.what(),
             "DuckDB");
    return HA_ERR_INTERNAL_ERROR;
  }
  return 0;
}

int ha_duckdb::key_exists(uint keynr, const uchar *rec, bool *exists)
{
  THD *thd= ha_thd();
  auto *ctx= get_duckdb_context(thd);
  const KEY *key= table->key_info + keynr;
  bool pk= keynr == table->s->primary_key;
  bool strings= key_has_string(key);
  if (pk)
  {
    int state= ctx->appender_key_state(table, rec);
    if (state == 1)
    {
      *exists= true;
      return 0;
    }
    if (!strings && (state == 0 || pk_above_bound(rec)))
    {
      *exists= false;
      return 0;
    }
  }
  if (key_filter_absent(keynr, rec))
  {
    *exists= false;
    return 0;
  }
  if (!pk || strings ||
      ctx->get_batch_state() == myduck::BatchState::IN_INSERT_ONLY_BATCH)
  {
    if (duckdb_group_barrier(thd, false))
      return HA_DUCKDB_DML_ERROR;
    std::string error_msg;
    if (ctx->flush_appenders(error_msg))
    {
      my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_APPEND_ERROR,
               error_msg.c_str(), "DuckDB");
      return HA_DUCKDB_APPEND_ERROR;
    }
  }
  return find_key_row("SELECT 1 FROM " + qualified_name() + " WHERE " +
                          key_condition(key, rec) + " LIMIT 1",
                      false, exists);
}

int ha_duckdb::check_unique_write(const uchar *rec)
{
  m_dup_key= MAX_KEY;
  if (!unique_checks_needed())
    return 0;
  THD *thd= ha_thd();
  auto *ctx= get_duckdb_context(thd);
  uint pk= table->s->primary_key;
  bool defer= m_bulk && !m_extra_ignore && !m_extra_replace &&
              !m_extra_update && pk != MAX_KEY;
  if (defer && !m_bulk_started)
  {
    m_bulk_started= true;
    m_bulk_defer= !table_has_rowid_column(table);
    for (uint k= 0; k < table->s->keys && m_bulk_defer; k++)
      if (k != pk && key_checkable(table->key_info + k))
        m_bulk_defer= false;
    myduck::BatchState state= ctx->get_batch_state();
    m_bulk_tracked= dml_in_batch &&
                    (state == myduck::BatchState::IN_MIX_BATCH ||
                     (state == myduck::BatchState::UNDEFINED &&
                      ctx->force_mixed));
    if (m_bulk_defer && !m_bulk_tracked)
    {
      std::string error_msg;
      if (ctx->flush_appenders(error_msg))
      {
        my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_APPEND_ERROR,
                 error_msg.c_str(), "DuckDB");
        return HA_DUCKDB_APPEND_ERROR;
      }
      DatabaseTableNames dt(table->s->normalized_path.str);
      int64_t b= 0;
      if (duckdb_local_row_boundary(ctx->get_connection(), dt.db_name,
                                    dt.table_name, b, error_msg))
      {
        my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_INTERNAL_ERROR,
                 error_msg.c_str(), "DuckDB");
        return HA_ERR_INTERNAL_ERROR;
      }
      m_bulk_boundary= b;
    }
  }
  if (defer && m_bulk_defer)
  {
    if (!m_bulk_tracked)
    {
      if (!pk_above_bound(rec) && !key_filter_absent(pk, rec))
        m_bulk_need_check= true;
      return 0;
    }
    int state= ctx->appender_key_state(table, rec);
    if (state == 1)
    {
      m_dup_key= pk;
      return HA_ERR_FOUND_DUPP_KEY;
    }
    if (state == 0 || pk_above_bound(rec) || key_filter_absent(pk, rec))
      return 0;
    if (m_pending_keys.empty())
    {
      DatabaseTableNames dt(table->s->normalized_path.str);
      std::string error_msg;
      int64_t b= 0;
      if (duckdb_local_row_boundary(ctx->get_connection(), dt.db_name,
                                    dt.table_name, b, error_msg))
      {
        my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_INTERNAL_ERROR,
                 error_msg.c_str(), "DuckDB");
        return HA_ERR_INTERNAL_ERROR;
      }
      m_pending_boundary= b;
    }
    m_pending_keys.push_back(key_condition(table->key_info + pk, rec));
    if (m_pending_keys.size() >= 1000)
      return verify_pending_keys();
    return 0;
  }
  for (uint k= 0; k < table->s->keys; k++)
  {
    const KEY *key= table->key_info + k;
    if (!key_checkable(key) || key_has_null(key, rec))
      continue;
    bool exists= false;
    int err= key_exists(k, rec, &exists);
    if (err)
      return err;
    if (exists)
    {
      m_dup_key= k;
      return HA_ERR_FOUND_DUPP_KEY;
    }
  }
  return 0;
}

int ha_duckdb::check_unique_update(const uchar *old_rec, const uchar *new_rec)
{
  m_dup_key= MAX_KEY;
  if (!unique_checks_needed())
    return 0;
  for (uint k= 0; k < table->s->keys; k++)
  {
    const KEY *key= table->key_info + k;
    if (!key_checkable(key) || key_has_null(key, new_rec) ||
        !key_differs(table, key, old_rec, new_rec))
      continue;
    bool exists= false;
    int err= key_exists(k, new_rec, &exists);
    if (err)
      return err;
    if (exists)
    {
      m_dup_key= k;
      return HA_ERR_FOUND_DUPP_KEY;
    }
  }
  return 0;
}

int ha_duckdb::verify_pending_keys()
{
  if (m_pending_keys.empty())
    return 0;
  std::string where= "(";
  for (size_t i= 0; i < m_pending_keys.size(); i++)
  {
    if (i)
      where+= " OR ";
    where+= m_pending_keys[i];
  }
  where+= ")";
  m_pending_keys.clear();
  if (!table_has_rowid_column(table))
    where+= " AND rowid < " + std::to_string(m_pending_boundary);
  bool found= false;
  int err= find_key_row("SELECT * FROM " + qualified_name() + " WHERE " +
                            where + " LIMIT 1",
                        true, &found);
  if (err)
    return err;
  if (found)
  {
    m_dup_key= table->s->primary_key;
    return HA_ERR_FOUND_DUPP_KEY;
  }
  return 0;
}

int ha_duckdb::verify_bulk_rows()
{
  auto *ctx= get_duckdb_context(ha_thd());
  std::string error_msg;
  if (ctx->flush_appenders(error_msg))
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_APPEND_ERROR,
             error_msg.c_str(), "DuckDB");
    return HA_DUCKDB_APPEND_ERROR;
  }
  const KEY *key= table->key_info + table->s->primary_key;
  std::string cols;
  for (uint i= 0; i < key->user_defined_key_parts; i++)
  {
    Field *f= key->key_part[i].field;
    if (i)
      cols+= ", ";
    cols+= quote_duckdb_identifier(f->field_name.str, f->field_name.length);
  }
  std::string t= qualified_name();
  std::string query=
      "WITH n AS (SELECT DISTINCT " + cols + " FROM " + t +
      " WHERE rowid >= " + std::to_string(m_bulk_boundary) +
      "), d AS (SELECT " + cols + " FROM " + t + " JOIN n USING (" + cols +
      ") GROUP BY " + cols + " HAVING count(*) > 1 LIMIT 1) SELECT 1 FROM d";
  bool found= false;
  int err= find_key_row(query, false, &found);
  if (err || !found)
    return err;
  std::string b= std::to_string(m_bulk_boundary);
  query= "WITH n AS (SELECT DISTINCT " + cols + " FROM " + t +
         " WHERE rowid >= " + b + "), c AS (SELECT " + t +
         ".rowid AS r, count(*) OVER (PARTITION BY " + cols + " ORDER BY " +
         t + ".rowid ROWS UNBOUNDED PRECEDING) AS k FROM " + t +
         " JOIN n USING (" + cols + ")) SELECT * FROM " + t +
         " WHERE rowid = (SELECT min(r) FROM c WHERE k > 1 AND r >= " + b +
         ")";
  err= find_key_row(query, true, &found);
  if (err)
    return err;
  m_dup_key= table->s->primary_key;
  return HA_ERR_FOUND_DUPP_KEY;
}

void ha_duckdb::start_bulk_insert(ha_rows, uint)
{
  m_bulk= true;
  m_bulk_started= false;
  m_bulk_defer= false;
  m_bulk_need_check= false;
  m_pending_keys.clear();
}

void ha_duckdb::undo_deferred_bulk()
{
  THD *thd= ha_thd();
  if (!thd_test_options(thd, OPTION_NOT_AUTOCOMMIT | OPTION_BEGIN) ||
      myduck::thd_is_replication_applier(thd))
    return;
  auto *ctx= get_duckdb_context(thd);
  if (!ctx->stmt_flushed)
  {
    if (!ctx->stmt_rollback())
      return;
    ctx->txn_doomed= true;
    return;
  }
  std::string error_msg;
  if (ctx->flush_appenders(error_msg))
    return;
  auto result= myduck::duckdb_query(
      ctx->get_connection(), "DELETE FROM " + qualified_name() +
                                 " WHERE rowid >= " +
                                 std::to_string(m_bulk_boundary));
  if (!result->HasError())
    ctx->stmt_end();
}

int ha_duckdb::end_bulk_insert()
{
  int err= 0;
  if (m_bulk_defer)
  {
    err= verify_pending_keys();
    if (!err && m_bulk_need_check)
      err= verify_bulk_rows();
    if (err && !m_bulk_tracked)
      undo_deferred_bulk();
  }
  m_bulk= false;
  m_bulk_started= false;
  m_bulk_defer= false;
  m_bulk_need_check= false;
  m_pending_keys.clear();
  if (err)
    my_errno= err;
  return err;
}

int ha_duckdb::reset()
{
  m_extra_ignore= false;
  m_extra_replace= false;
  m_extra_update= false;
  m_bulk= false;
  m_bulk_started= false;
  m_bulk_defer= false;
  m_bulk_need_check= false;
  m_pending_keys.clear();
  m_checks_needed= -1;
  m_private= -1;
  m_pk_bound_failed= false;
  return 0;
}

/* ----- DML operations ----- */

int ha_duckdb::write_row(const uchar *buf)
{
  DBUG_ENTER("ha_duckdb::write_row");
  int ret= 0;
  THD *thd= ha_thd();

  DBUG_ASSERT(table_share != nullptr && table != nullptr);
  MY_BITMAP *org_bitmap= dbug_tmp_use_all_columns(table, &table->read_set);

  ret= duckdb_register_trx(thd);
  if (ret)
  {
    dbug_tmp_restore_column_map(&table->read_set, org_bitmap);
    DBUG_RETURN(ret);
  }

  /*
    Fill the AUTO_INCREMENT field. Every row reaches DuckDB with all columns
    materialized (both the Appender and the SQL insert paths), so the value
    must be assigned here; the sequence-backed column default in DuckDB is
    never consulted on this path.
  */
  if (table->next_number_field && buf == table->record[0] &&
      (ret= update_auto_increment()))
  {
    dbug_tmp_restore_column_map(&table->read_set, org_bitmap);
    DBUG_RETURN(ret);
  }

  m_pk_cached= false;
  ret= check_unique_write(buf);
  if (ret)
  {
    dbug_tmp_restore_column_map(&table->read_set, org_bitmap);
    DBUG_RETURN(ret);
  }

  myduck::BatchState batch_state;
  ret= get_batch_state(thd, true, &batch_state);
  if (ret)
  {
    dbug_tmp_restore_column_map(&table->read_set, org_bitmap);
    DBUG_RETURN(ret);
  }

  if (batch_state == myduck::BatchState::NOT_IN_BATCH)
  {
    InsertConvertor convertor(table, false);
    ret= execute_dml(thd, &convertor);
    if (ret == 0)
    {
      get_duckdb_context(thd)->stmt_sql_rows++;
      srv_duckdb_status.duckdb_rows_insert++;
    }
  }
  else
  {
    if (m_first_write)
    {
      build_duckdb_blob_map(table->field, &m_blob_map);
      m_first_write= false;
    }
    auto *ctx= get_duckdb_context(thd);
    ret= ctx->append_row_insert(table, &m_blob_map);
    if (ret == 0 && (ret= duckdb_par_big_txn(thd, ctx)))
    {
      dbug_tmp_restore_column_map(&table->read_set, org_bitmap);
      DBUG_RETURN(ret);
    }
    if (ret == 0)
    {
      ctx->stmt_appended++;
      srv_duckdb_status.duckdb_rows_insert_in_batch++;
    }
    else
    {
      /* Appender failed (e.g. table not yet created during ALTER TABLE).
         Fall back to non-batch SQL insert. */
      ctx->set_batch_state(myduck::BatchState::NOT_IN_BATCH);
      InsertConvertor convertor(table, false);
      ret= execute_dml(thd, &convertor);
      if (ret == 0)
      {
        ctx->stmt_sql_rows++;
        srv_duckdb_status.duckdb_rows_insert++;
      }
    }
  }

  if (ret == 0)
  {
    raise_pk_bound(buf);
    key_filter_add(buf, nullptr);
  }
  dbug_tmp_restore_column_map(&table->read_set, org_bitmap);
  DBUG_RETURN(ret);
}

/*
  Consume `want` ids from the table's AUTO_INCREMENT sequence in one query
  and return the first id of the block, or 0 on failure (a sequence value is
  never 0: CREATE SEQUENCE is emitted with START WITH >= 1).

  nextval() calls of a concurrent DuckDB-side writer (batch ingestion through
  run_in_duckdb relying on the column default) may interleave with ours
  inside this query. The ids missing from our span belong to that writer, so
  such a block must not be handed out; detect it by comparing the span width
  with the block size and retry. MariaDB-side callers cannot cause this: they
  are serialized on the share's autoinc_refill_mutex.
*/
static ulonglong reserve_autoinc_block(THD *thd, const char *db_name,
                                       const char *table_name, ulonglong want)
{
  /*
    The qualified sequence name is a quoted identifier nested inside a
    single-quoted string literal argument to nextval(). Escape the inner
    identifiers (doubling ") and then escape the result for the enclosing
    literal (doubling ') so a crafted schema/table name cannot inject SQL
    (MDEV-40653).
  */
  std::string qualified=
      quote_duckdb_identifier(std::string(db_name)) + "." +
      quote_duckdb_identifier(autoinc_sequence_name(table_name));
  std::string escaped;
  escaped.reserve(qualified.size());
  for (char c : qualified)
  {
    if (c == '\'')
      escaped.push_back('\'');
    escaped.push_back(c);
  }
  std::string query=
      "SELECT min(x), max(x) FROM (SELECT nextval('" + escaped +
      "') AS x FROM range(" + std::to_string(want) + ")) t";

  auto *ctx= get_duckdb_context(thd);
  for (int attempt= 0; attempt < 3; attempt++)
  {
    auto result= myduck::duckdb_query(ctx->get_connection(), query);
    if (result == nullptr || result->HasError())
      return 0;
    auto chunk= result->Fetch();
    if (chunk == nullptr || chunk->size() == 0)
      return 0;
    int64_t lo= chunk->GetValue(0, 0).GetValue<int64_t>();
    int64_t hi= chunk->GetValue(1, 0).GetValue<int64_t>();
    if ((ulonglong) (hi - lo) + 1 == want)
      return (ulonglong) lo;
  }
  return 0;
}

void ha_duckdb::get_auto_increment(ulonglong offset, ulonglong increment,
                                   ulonglong nb_desired_values,
                                   ulonglong *first_value,
                                   ulonglong *nb_reserved_values)
{
  DBUG_ENTER("ha_duckdb::get_auto_increment");

  /*
    The server rounds the first value up to the offset/increment grid
    (handler.cc:4389: at most first + increment - 1) and then steps
    `increment` at a time, so it uses ids <= first + nb_desired * increment
    - 1. Consume exactly that many from the cache to keep the server inside
    our block while leaving no unused ids behind.
  */
  ulonglong need= nb_desired_values * increment;
  if (need / increment != nb_desired_values) /* multiplication overflow */
  {
    *first_value= ULONGLONG_MAX;
    *nb_reserved_values= 0;
    DBUG_VOID_RETURN;
  }

  Duckdb_share::Autoinc_range cur= share->autoinc_range.load();
  for (;;)
  {
    /* Fast path: claim [cur.next, cur.next + need) with one CAS. */
    while (cur.end - cur.next >= need)
    {
      Duckdb_share::Autoinc_range claimed= {cur.next + need, cur.end};
      if (share->autoinc_range.compare_exchange_weak(cur, claimed))
      {
        *first_value= cur.next;
        *nb_reserved_values= nb_desired_values;
        DBUG_VOID_RETURN;
      }
      /* CAS failure reloaded cur. */
    }

    mysql_mutex_lock(&share->autoinc_refill_mutex);
    cur= share->autoinc_range.load();
    if (cur.end - cur.next >= need)
    {
      /* Someone refilled while we waited; back to the fast path. */
      mysql_mutex_unlock(&share->autoinc_refill_mutex);
      continue;
    }

    ulonglong want= std::max(need, autoinc_cache_size);
    DatabaseTableNames dt(table->s->normalized_path.str);
    ulonglong first= reserve_autoinc_block(ha_thd(), dt.db_name.c_str(),
                                           dt.table_name.c_str(), want);
    if (first == 0)
    {
      mysql_mutex_unlock(&share->autoinc_refill_mutex);
      /* The only failure signal the server understands. */
      *first_value= ULONGLONG_MAX;
      *nb_reserved_values= 0;
      DBUG_VOID_RETURN;
    }
    /*
      Publish the new block minus our own share. A plain store cannot clash
      with concurrent fast-path claims: those still come from the old range,
      which lies entirely below `first` because the sequence is monotonic.
      The remainder of the old block is dropped, not merged: ids between the
      two blocks may already belong to a DuckDB-side writer. The unused ids
      become gaps, which AUTO_INCREMENT permits.
    */
    share->autoinc_range.store({first + need, first + want});
    mysql_mutex_unlock(&share->autoinc_refill_mutex);

    *first_value= first;
    *nb_reserved_values= nb_desired_values;
    DBUG_VOID_RETURN;
  }
}

int ha_duckdb::update_row(const uchar *old_row, const uchar *new_row)
{
  DBUG_ENTER("ha_duckdb::update_row");
  int ret= 0;
  THD *thd= ha_thd();

  /*
    The batch path writes the whole record[0] as the new row version, so
    a replicated UPDATE needs a complete after-image. Rows_log_event::
    do_apply_event() narrows write_set to the after-image columns; with a
    MINIMAL or NOBLOB master the missing columns would silently get
    defaults. Reject such events instead.
  */
  if (myduck::thd_is_row_injection(thd) &&
      !bitmap_is_set_all(table->write_set))
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_DML_ERROR,
             "Replicated UPDATE lacks columns in the after-image; "
             "DuckDB tables require binlog_row_image=FULL on the master",
             "DuckDB");
    DBUG_RETURN(HA_DUCKDB_DML_ERROR);
  }

  if (!calc_row_difference(old_row, new_row, table))
    DBUG_RETURN(HA_ERR_RECORD_IS_THE_SAME);

  ret= duckdb_register_trx(thd);
  if (ret)
    DBUG_RETURN(ret);

  m_pk_cached= false;
  ret= check_unique_update(old_row, new_row);
  if (ret)
    DBUG_RETURN(ret);

  ret= key_write(old_row, new_row);
  if (ret >= 0)
  {
    if (ret == 0)
      get_duckdb_context(thd)->stmt_sql_rows++;
    DBUG_RETURN(ret);
  }

  myduck::BatchState batch_state;
  ret= get_batch_state(thd, false, &batch_state);
  if (ret)
    DBUG_RETURN(ret);

  if (batch_state == myduck::BatchState::NOT_IN_BATCH)
  {
    MY_BITMAP *saved_write_set= table->write_set;
    if (update_modified_column_only &&
        calc_row_difference(old_row, new_row, table))
      table->write_set= &table->tmp_set;

    UpdateConvertor update_convertor(table, old_row);
    if (m_have_rowid)
      update_convertor.set_rowid(m_cur_rowid);
    ret= execute_dml(thd, &update_convertor);
    table->write_set= saved_write_set;
    bitmap_clear_all(&table->tmp_set);
    if (ret == 0)
      srv_duckdb_status.duckdb_rows_update++;
  }
  else
  {
    auto *ctx= get_duckdb_context(thd);
    ret= ctx->append_row_update(table, old_row);
    if (ret == 0)
      ret= apply_lock_key(thd, ctx, ctx->last_delete_key(table));
    if (ret == 0 && duckdb_par_big_txn(thd, ctx))
      DBUG_RETURN(HA_ERR_GENERIC);
    if (ret == HA_ERR_LOCK_DEADLOCK)
      DBUG_RETURN(ret);
    if (ret == 0)
      srv_duckdb_status.duckdb_rows_update_in_batch++;
    else
    {
      ctx->set_batch_state(myduck::BatchState::NOT_IN_BATCH);
      UpdateConvertor update_convertor(table, old_row);
      if (m_have_rowid)
        update_convertor.set_rowid(m_cur_rowid);
      ret= execute_dml(thd, &update_convertor);
      if (ret == 0)
        srv_duckdb_status.duckdb_rows_update++;
    }
  }

  if (ret == 0)
  {
    get_duckdb_context(thd)->stmt_sql_rows++;
    raise_pk_bound(new_row);
    key_filter_add(new_row, old_row);
  }
  DBUG_RETURN(ret);
}

int ha_duckdb::delete_row(const uchar *buf)
{
  DBUG_ENTER("ha_duckdb::delete_row");
  int ret= 0;
  THD *thd= ha_thd();

  ret= duckdb_register_trx(thd);
  if (ret)
    DBUG_RETURN(ret);

  ret= key_write(buf, nullptr);
  if (ret >= 0)
  {
    if (ret == 0)
      get_duckdb_context(thd)->stmt_sql_rows++;
    DBUG_RETURN(ret);
  }

  myduck::BatchState batch_state;
  ret= get_batch_state(thd, false, &batch_state);
  if (ret)
    DBUG_RETURN(ret);

  const uchar *old_row= buf == table->record[0] ? nullptr : buf;
  if (batch_state == myduck::BatchState::NOT_IN_BATCH)
  {
    DeleteConvertor convertor(table, old_row);
    if (m_have_rowid && !old_row)
      convertor.set_rowid(m_cur_rowid);
    ret= execute_dml(thd, &convertor);
    if (ret == 0)
      srv_duckdb_status.duckdb_rows_delete++;
  }
  else
  {
    auto *ctx= get_duckdb_context(thd);
    ret= ctx->append_row_delete(table, old_row);
    if (ret == 0)
      ret= apply_lock_key(thd, ctx, ctx->last_delete_key(table));
    if (ret == 0 && duckdb_par_big_txn(thd, ctx))
      DBUG_RETURN(HA_ERR_GENERIC);
    if (ret == HA_ERR_LOCK_DEADLOCK)
      DBUG_RETURN(ret);
    if (ret == 0)
      srv_duckdb_status.duckdb_rows_delete_in_batch++;
    else
    {
      ctx->set_batch_state(myduck::BatchState::NOT_IN_BATCH);
      DeleteConvertor convertor(table, old_row);
      if (m_have_rowid && !old_row)
        convertor.set_rowid(m_cur_rowid);
      ret= execute_dml(thd, &convertor);
      if (ret == 0)
        srv_duckdb_status.duckdb_rows_delete++;
    }
  }

  if (ret == 0)
    get_duckdb_context(thd)->stmt_sql_rows++;
  DBUG_RETURN(ret);
}

/* ----- Index stubs (not supported) ----- */

static bool duckdb_string_charset(const CHARSET_INFO *cs)
{
  return !strcmp(cs->cs_name.str, "utf8mb3") ||
         !strcmp(cs->cs_name.str, "utf8mb4") ||
         !strcmp(cs->cs_name.str, "ascii");
}

bool ha_duckdb::key_part_pushable(const KEY_PART_INFO *kp) const
{
  Field *field= kp->field;
  if (!field || (kp->key_part_flag & HA_BLOB_PART))
    return false;
  switch (field->real_type())
  {
  case MYSQL_TYPE_TINY:
  case MYSQL_TYPE_SHORT:
  case MYSQL_TYPE_INT24:
  case MYSQL_TYPE_LONG:
  case MYSQL_TYPE_LONGLONG:
    return !(kp->key_part_flag & HA_VAR_LENGTH_PART);
  case MYSQL_TYPE_YEAR:
  case MYSQL_TYPE_NEWDATE:
  case MYSQL_TYPE_DATETIME2:
    return true;
  case MYSQL_TYPE_NEWDECIMAL:
    return static_cast<Field_new_decimal *>(field)->precision <= 38;
  case MYSQL_TYPE_VARCHAR:
  case MYSQL_TYPE_STRING:
    if (is_uuid_field(field) || kp->length != field->key_length())
      return false;
    return field->charset() == &my_charset_bin ||
           duckdb_string_charset(field->charset());
  default:
    return false;
  }
}

static const char *key_op_sql(int op)
{
  static const char *ops[]= {" = ", " >= ", " > ", " <= ", " < "};
  return ops[op];
}

static bool zero_date_part(const String &s)
{
  return s.length() < 10 || !strncmp(s.ptr(), "0000", 4) ||
         !strncmp(s.ptr() + 4, "-00", 3) || !strncmp(s.ptr() + 7, "-00", 3);
}

int ha_duckdb::key_part_value(std::string &lit, const KEY_PART_INFO *kp,
                              const uchar *v) const
{
  if (!key_part_pushable(kp))
    return 0;
  Field *field= kp->field;
  switch (field->real_type())
  {
  case MYSQL_TYPE_TINY:
  case MYSQL_TYPE_SHORT:
  case MYSQL_TYPE_INT24:
  case MYSQL_TYPE_LONG:
  case MYSQL_TYPE_LONGLONG:
  case MYSQL_TYPE_YEAR:
    if (field->flags & UNSIGNED_FLAG)
      lit= std::to_string((ulonglong) field->val_int(v));
    else
      lit= std::to_string(field->val_int(v));
    return 1;
  case MYSQL_TYPE_NEWDATE:
  case MYSQL_TYPE_DATETIME2: {
    char buf[MAX_DATETIME_FULL_WIDTH + 1];
    String s(buf, sizeof(buf), &my_charset_latin1);
    field->val_str(&s, v);
    if (zero_date_part(s))
      return 0;
    lit= std::string(field->real_type() == MYSQL_TYPE_NEWDATE ? "DATE '"
                                                               : "TIMESTAMP '") +
         std::string(s.ptr(), s.length()) + "'";
    return 1;
  }
  case MYSQL_TYPE_NEWDECIMAL: {
    auto *dec= static_cast<Field_new_decimal *>(field);
    char buf[DECIMAL_MAX_STR_LENGTH + 1];
    String s(buf, sizeof(buf), &my_charset_latin1);
    field->val_str(&s, v);
    lit= "CAST('" + std::string(s.ptr(), s.length()) + "' AS DECIMAL(" +
         std::to_string(dec->precision) + "," + std::to_string(dec->dec) +
         "))";
    return 1;
  }
  case MYSQL_TYPE_VARCHAR:
  case MYSQL_TYPE_STRING: {
    const uchar *data= v;
    size_t len= kp->length;
    if (kp->key_part_flag & HA_VAR_LENGTH_PART)
    {
      len= uint2korr(v);
      data= v + HA_KEY_BLOB_LENGTH;
    }
    if (field->charset() == &my_charset_bin)
    {
      static const char hex[]= "0123456789ABCDEF";
      lit= "'";
      for (size_t i= 0; i < len; i++)
      {
        lit+= "\\x";
        lit+= hex[data[i] >> 4];
        lit+= hex[data[i] & 15];
      }
      lit+= "'::BLOB";
      return 1;
    }
    if (field->real_type() == MYSQL_TYPE_STRING)
      while (len && data[len - 1] == ' ')
        len--;
    lit.clear();
    for (size_t i= 0; i < len; i++)
    {
      uchar c= data[i];
      if (c == 0 || c == '\\' || c == '`')
        return 0;
      if (c == '\'')
        lit+= '\'';
      lit+= (char) c;
    }
    return -1;
  }
  default:
    return 0;
  }
}

bool ha_duckdb::key_part_cond(std::string &out, const KEY_PART_INFO *kp,
                              const uchar *v, Key_op op) const
{
  std::string lit;
  int kind= key_part_value(lit, kp, v);
  if (!kind)
    return false;
  Field *field= kp->field;
  std::string col= quote_duckdb_identifier(
      std::string(field->field_name.str, field->field_name.length));
  const char *op_sql= key_op_sql((int) op);
  if (kind > 0)
  {
    out+= col + op_sql + lit;
    return true;
  }
  const CHARSET_INFO *cs= field->charset();
  if ((cs->state & MY_CS_BINSORT) && op == Key_op::EQ)
  {
    if (cs->state & MY_CS_NOPAD)
    {
      out+= col + " COLLATE POSIX = '" + lit + "'";
      return true;
    }
    while (!lit.empty() && lit.back() == ' ')
      lit.pop_back();
    out+= "(" + col + " COLLATE POSIX >= '" + lit + "' AND " + col +
          " COLLATE POSIX < '" + lit + "!')";
    return true;
  }
  out+= "mdb_collate_cmp(" + col + ", '" + lit + "', " +
        std::to_string(cs->number) + ")" + op_sql + "0";
  return true;
}

ulong ha_duckdb::index_flags(uint inx, uint part, bool all_parts) const
{
  if (table_share->primary_key == MAX_KEY || inx >= table_share->keys)
    return 0;
  const KEY &key= table_share->key_info[inx];
  uint last= all_parts ? key.user_defined_key_parts - 1 : part;
  for (uint i= 0; i <= last && i < key.user_defined_key_parts; i++)
    if (!key_part_pushable(&key.key_part[i]))
      return 0;
  return HA_READ_NEXT | HA_READ_RANGE | HA_KEY_SCAN_NOT_ROR;
}

int ha_duckdb::index_init(uint idx, bool)
{
  DBUG_ENTER("ha_duckdb::index_init");
  active_index= idx;
  if (table->s->primary_key == MAX_KEY)
    DBUG_RETURN(HA_ERR_WRONG_COMMAND);
  query_result.reset();
  current_chunk.reset();
  m_idx_reading= false;
  kc_reset();
  m_kc_off= !table_read_only_in_stmt();
  m_art_off= false;
  m_art_serving= false;
  m_art_chunk.reset();
  DBUG_RETURN(prepare_read());
}

int ha_duckdb::index_end()
{
  DBUG_ENTER("ha_duckdb::index_end");
  active_index= MAX_KEY;
  query_result.reset();
  current_chunk.reset();
  m_idx_reading= false;
  end_range= nullptr;
  m_mrr_own= false;
  m_scan_rowid= false;
  m_have_rowid= false;
  m_mrr_ranges.clear();
  m_mrr_hash.clear();
  m_mrr_branches.clear();
  kc_reset();
  m_art_serving= false;
  m_art_chunk.reset();
  DBUG_RETURN(0);
}

bool ha_duckdb::table_read_only_in_stmt() const
{
  return myduck::thd_reads_table_only(ha_thd(), table->s);
}

std::string ha_duckdb::key_select_list()
{
  m_proj_active= false;
  if (table->s->virtual_fields || !table_read_only_in_stmt())
    return "*";
  std::vector<bool> need(table->s->fields);
  for (uint i= 0; i < table->s->fields; i++)
    need[i]= bitmap_is_set(table->read_set, i);
  KEY *pk= table->key_info + table->s->primary_key;
  for (uint i= 0; i < pk->user_defined_key_parts; i++)
    need[pk->key_part[i].fieldnr - 1]= true;
  if (active_index < table->s->keys)
  {
    KEY *k= table->key_info + active_index;
    for (uint i= 0; i < k->user_defined_key_parts; i++)
      need[k->key_part[i].fieldnr - 1]= true;
  }
  bool all= true;
  for (uint i= 0; i < table->s->fields; i++)
    all= all && need[i];
  std::string list;
  m_proj.clear();
  if (!all)
    for (uint i= 0; i < table->s->fields; i++)
      if (need[i])
      {
        Field *f= table->field[i];
        list+= (list.empty() ? "" : ", ") +
               quote_duckdb_identifier(
                   std::string(f->field_name.str, f->field_name.length));
        m_proj.push_back(i);
      }
  if (all || list.empty())
    return "*";
  m_proj_active= true;
  return list;
}

std::string ha_duckdb::key_query_table() const
{
  return quote_duckdb_identifier(
             std::string(table->s->db.str, table->s->db.length)) +
         "." +
         quote_duckdb_identifier(std::string(table->s->table_name.str,
                                             table->s->table_name.length));
}

int ha_duckdb::run_key_query(const std::string &where, bool order)
{
  std::string query=
      "SELECT " + key_select_list() + " FROM " + key_query_table();
  if (!where.empty())
    query+= " WHERE " + where;
  if (order)
  {
    KEY *key= table->key_info + active_index;
    for (uint i= 0; i < key->user_defined_key_parts; i++)
    {
      query+= i ? ", " : " ORDER BY ";
      Field *f= key->key_part[i].field;
      query+= quote_duckdb_identifier(
          std::string(f->field_name.str, f->field_name.length));
    }
  }
  return start_key_query(query, false, m_proj_active);
}

int ha_duckdb::start_key_query(const std::string &query, bool tagged,
                               bool projected)
{
  m_proj_active= projected;
  current_chunk.reset();
  current_row_index= 0;
  m_paged= false;
  m_scan_rowid= tagged;
  m_have_rowid= false;
  auto *ctx= get_duckdb_context(ha_thd());
  query_result= myduck::duckdb_query(ctx->get_connection(), query);
  if (query_result->HasError())
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_INTERNAL_ERROR,
             query_result->GetError().c_str(), "DuckDB");
    query_result.reset();
    return HA_ERR_INTERNAL_ERROR;
  }
  m_idx_reading= true;
  return 0;
}

std::string ha_duckdb::key_range_where(const KEY *key_info, const uchar *lo,
                                       uint lo_len,
                                       enum ha_rkey_function lo_flag,
                                       const uchar *hi, uint hi_len,
                                       enum ha_rkey_function hi_flag) const
{
  std::string where;
  auto add= [&where](const std::string &c) {
    if (!c.empty())
      where+= (where.empty() ? "" : " AND ") + c;
  };
  auto null_cond= [](const KEY_PART_INFO *kp, bool is_null) {
    return quote_duckdb_identifier(std::string(kp->field->field_name.str,
                                               kp->field->field_name.length)) +
           (is_null ? " IS NULL" : " IS NOT NULL");
  };
  bool exact=
      lo && (lo_flag == HA_READ_KEY_EXACT || lo_flag == HA_READ_PREFIX);
  uint off= 0;
  for (uint i= 0; i < key_info->user_defined_key_parts; i++)
  {
    const KEY_PART_INFO *kp= key_info->key_part + i;
    bool has_lo= lo && off < lo_len;
    bool has_hi= !exact && hi && off < hi_len;
    if (!has_lo && !has_hi)
      break;
    uint skip= kp->null_bit ? 1 : 0;
    bool lo_null= has_lo && kp->null_bit && lo[off];
    bool hi_null= has_hi && kp->null_bit && hi[off];
    bool lo_last= has_lo && off + kp->store_length >= lo_len;
    bool hi_last= has_hi && off + kp->store_length >= hi_len;
    const uchar *lv= has_lo ? lo + off + skip : nullptr;
    const uchar *hv= has_hi ? hi + off + skip : nullptr;
    off+= kp->store_length;
    std::string c;
    if (exact || (has_lo && has_hi && !lo_last && !hi_last &&
                  !memcmp(lo + off - kp->store_length,
                          hi + off - kp->store_length, kp->store_length)))
    {
      if (lo_null)
        add(null_cond(kp, true));
      else if (key_part_cond(c, kp, lv, Key_op::EQ))
        add(c);
      continue;
    }
    if (has_lo && lo_null)
    {
      if (lo_flag == HA_READ_AFTER_KEY && lo_last)
        add(null_cond(kp, false));
    }
    else if (has_lo &&
             key_part_cond(c, kp, lv,
                           lo_flag == HA_READ_AFTER_KEY && lo_last ? Key_op::GT
                                                                   : Key_op::GE))
      add(c);
    bool nulls_below=
        kp->null_bit &&
        (!has_lo || (lo_null && !(lo_flag == HA_READ_AFTER_KEY && lo_last)));
    c.clear();
    if (has_hi && hi_null)
    {
      if (!(hi_flag == HA_READ_BEFORE_KEY && hi_last))
        add(null_cond(kp, true));
    }
    else if (has_hi &&
             key_part_cond(c, kp, hv,
                           hi_flag == HA_READ_BEFORE_KEY && hi_last ? Key_op::LT
                                                                    : Key_op::LE))
      add(nulls_below ? "(" + c + " OR " + null_cond(kp, true) + ")" : c);
    break;
  }
  return where;
}

int ha_duckdb::key_lookup(const uchar *key, key_part_map keypart_map,
                          enum ha_rkey_function find_flag,
                          const key_range *end_key, bool order)
{
  KEY *key_info= table->key_info + active_index;
  m_idx_reading= false;
  m_kc_serving= false;
  m_art_serving= false;
  m_lo_len= 0;
  m_lo_flag= find_flag;
  if (key)
  {
    switch (find_flag)
    {
    case HA_READ_KEY_EXACT:
    case HA_READ_PREFIX:
    case HA_READ_KEY_OR_NEXT:
    case HA_READ_AFTER_KEY:
      break;
    default:
      return HA_ERR_WRONG_COMMAND;
    }
    m_lo_len= calculate_key_len(table, active_index, key, keypart_map);
    m_lo_key.assign(key, key + m_lo_len);
  }

  std::string where= key_range_where(
      key_info, key ? m_lo_key.data() : nullptr, m_lo_len, find_flag,
      end_key ? end_key->key : nullptr, end_key ? end_key->length : 0,
      end_key ? end_key->flag : HA_READ_KEY_EXACT);
  return run_key_query(where, order);
}

bool ha_duckdb::key_row_in_range()
{
  if (m_lo_len)
  {
    int c= key_cmp(table->key_info[active_index].key_part, m_lo_key.data(),
                   m_lo_len);
    if (m_lo_flag == HA_READ_KEY_EXACT || m_lo_flag == HA_READ_PREFIX)
    {
      if (c)
        return false;
    }
    else if (m_lo_flag == HA_READ_AFTER_KEY ? c <= 0 : c < 0)
      return false;
  }
  if (end_range && compare_key(end_range) > 0)
    return false;
  return true;
}

int ha_duckdb::next_in_key_range(uchar *buf)
{
  if (m_kc_serving)
    return kc_serve_next(buf);
  if (m_art_serving)
    return art_serve_next(buf);
  if (!m_idx_reading || !query_result)
    return HA_ERR_END_OF_FILE;
  my_ptrdiff_t diff= buf - table->record[0];
  for (;;)
  {
    int err= fetch_row(buf);
    if (err)
      return err;
    if (diff)
      for (Field **f= table->field; *f; f++)
        (*f)->move_field_offset(diff);
    bool in_range= key_row_in_range();
    if (diff)
      for (Field **f= table->field; *f; f++)
        (*f)->move_field_offset(-diff);
    if (in_range)
      return 0;
  }
}

void ha_duckdb::kc_reset()
{
  m_kc_chunks.clear();
  m_kc_rows.clear();
  m_kc_valid= false;
  m_kc_whole= false;
  m_kc_serving= false;
  m_kc_have_last= false;
  m_kc_misses= 0;
  m_kc_window= KC_WINDOW_START;
  m_kc_reader_chunk= UINT32_MAX;
}

bool ha_duckdb::kc_eligible(uint parts) const
{
  if (m_kc_off || active_index >= table->s->keys)
    return false;
  KEY *k= table->key_info + active_index;
  if (!parts || parts > k->user_defined_key_parts)
    return false;
  for (uint i= 0; i < parts; i++)
    if (!key_part_pushable(k->key_part + i))
      return false;
  return true;
}

int ha_duckdb::kc_fill(const std::string &where, uint parts)
{
  KEY *ki= table->key_info + active_index;
  ulonglong max_rows= where.empty() ? KC_MAX_ROWS : KC_WINDOW_MAX;
  std::string query= "SELECT " + key_select_list() + " FROM " +
                     key_query_table();
  if (!where.empty())
    query+= " WHERE " + where;
  query+= " LIMIT " + std::to_string(max_rows + 1);
  m_kc_valid= false;
  m_kc_chunks.clear();
  m_kc_rows.clear();
  m_kc_reader_chunk= UINT32_MAX;
  m_kc_proj= m_proj;
  m_kc_proj_active= m_proj_active;
  auto *ctx= get_duckdb_context(ha_thd());
  auto res= myduck::duckdb_query(ctx->get_connection(), query);
  if (res->HasError())
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_INTERNAL_ERROR,
             res->GetError().c_str(), "DuckDB");
    return HA_ERR_INTERNAL_ERROR;
  }
  ulonglong n= 0;
  while (auto chunk= res->Fetch())
  {
    if (!chunk->size())
      break;
    n+= chunk->size();
    if (n > max_rows)
    {
      m_kc_chunks.clear();
      return -1;
    }
    m_kc_chunks.push_back(std::move(chunk));
  }
  std::vector<int> col(parts);
  uint key_len= 0;
  for (uint i= 0; i < parts; i++)
  {
    uint fi= ki->key_part[i].fieldnr - 1;
    col[i]= (int) fi;
    if (m_kc_proj_active)
      col[i]= (int) (std::find(m_kc_proj.begin(), m_kc_proj.end(), fi) -
                     m_kc_proj.begin());
    key_len+= ki->key_part[i].store_length;
  }
  std::vector<uchar> buf(key_len);
  THD *thd= ha_thd();
  m_kc_rows.reserve(n);
  for (uint32 c= 0; c < m_kc_chunks.size(); c++)
  {
    m_kc_reader.reset(*m_kc_chunks[c]);
    for (uint32 r= 0; r < m_kc_chunks[c]->size(); r++)
    {
      for (uint i= 0; i < parts; i++)
        m_kc_reader.store(ki->key_part[i].field, col[i], r, thd);
      key_copy(buf.data(), table->record[0], ki, key_len);
      m_kc_rows.push_back({key_hashnr(ki, parts, buf.data()), c, r});
    }
  }
  std::sort(m_kc_rows.begin(), m_kc_rows.end());
  m_kc_parts= parts;
  m_kc_valid= true;
  return 0;
}

int ha_duckdb::kc_serve_next(uchar *buf)
{
  while (m_kc_it != m_kc_end)
  {
    Kc_row r= *m_kc_it++;
    if (r.chunk != m_kc_reader_chunk)
    {
      m_kc_reader.reset(*m_kc_chunks[r.chunk]);
      m_kc_reader_chunk= r.chunk;
    }
    m_proj_active= m_kc_proj_active;
    if (m_proj != m_kc_proj)
      m_proj= m_kc_proj;
    store_chunk_row(buf, *m_kc_chunks[r.chunk], m_kc_reader, r.row, false);
    if (key_row_in_range())
      return 0;
  }
  m_kc_serving= false;
  return HA_ERR_END_OF_FILE;
}

int ha_duckdb::kc_lookup(uchar *buf, const uchar *key,
                         key_part_map keypart_map)
{
  uint parts= my_count_bits(keypart_map);
  if (keypart_map != (((key_part_map) 1 << parts) - 1) || !kc_eligible(parts))
    return -1;
  KEY *ki= table->key_info + active_index;
  uint len= calculate_key_len(table, active_index, key, keypart_map);
  KEY_PART_INFO *last= ki->key_part + parts - 1;
  uint plen= len - last->store_length;
  bool last_null= last->null_bit && key[plen];
  bool windowed= false;
  switch (last->field->real_type())
  {
  case MYSQL_TYPE_TINY:
  case MYSQL_TYPE_SHORT:
  case MYSQL_TYPE_INT24:
  case MYSQL_TYPE_LONG:
    windowed= !last_null;
    break;
  case MYSQL_TYPE_LONGLONG:
    windowed= !last_null && !(last->field->flags & UNSIGNED_FLAG);
    break;
  default:
    break;
  }
  longlong v= windowed ? last->field->val_int(key + plen +
                                              (last->null_bit ? 1 : 0))
                       : 0;
  if (windowed && v > LONGLONG_MAX - (longlong) KC_WINDOW_MAX)
    windowed= false;
  bool same_prefix= m_kc_prefix.size() == plen &&
                    !memcmp(m_kc_prefix.data(), key, plen);
  bool covered= m_kc_valid && m_kc_parts == parts &&
                (m_kc_whole ||
                 (windowed && same_prefix && v >= m_kc_lo && v < m_kc_hi));
  if (!covered)
  {
    bool seq= windowed && m_kc_have_last &&
              m_kc_last_prefix.size() == plen &&
              !memcmp(m_kc_last_prefix.data(), key, plen) && v > m_kc_last_v &&
              (ulonglong) (v - m_kc_last_v) <= m_kc_window;
    m_kc_have_last= windowed;
    m_kc_last_prefix.assign(key, key + plen);
    m_kc_last_v= v;
    ulonglong est= share ? share->est_rows.load() : 0;
    ulonglong row_bytes= 0;
    for (uint i= 0; i < table->s->fields; i++)
      if (bitmap_is_set(table->read_set, i))
        row_bytes+= table->field[i]->flags & BLOB_FLAG
                        ? 256
                        : table->field[i]->pack_length();
    for (uint i= 0; i < parts; i++)
      row_bytes+= ki->key_part[i].store_length;
    bool whole= est && est <= KC_MAX_ROWS &&
                est * (row_bytes + sizeof(Kc_row)) <= KC_WHOLE_MAX_BYTES &&
                m_kc_misses >= MY_MAX(64ULL, est / 2000);
    int err;
    if (whole)
    {
      err= kc_fill("", parts);
      if (err > 0)
        return err;
      if (err)
      {
        m_kc_off= true;
        return -1;
      }
      m_kc_whole= true;
    }
    else if (seq)
    {
      std::string where;
      uint off= 0;
      for (uint i= 0; i + 1 < parts; i++)
      {
        KEY_PART_INFO *kp= ki->key_part + i;
        std::string c;
        if (kp->null_bit && key[off])
          c= quote_duckdb_identifier(std::string(
                 kp->field->field_name.str, kp->field->field_name.length)) +
             " IS NULL";
        else
          key_part_cond(c, kp, key + off + (kp->null_bit ? 1 : 0),
                        Key_op::EQ);
        if (!c.empty())
          where+= (where.empty() ? "" : " AND ") + c;
        off+= kp->store_length;
      }
      std::string col= quote_duckdb_identifier(std::string(
          last->field->field_name.str, last->field->field_name.length));
      where+= (where.empty() ? "" : " AND ") + col +
               " >= " + std::to_string(v) + " AND " + col + " < " +
               std::to_string(v + (longlong) m_kc_window);
      err= kc_fill(where, parts);
      if (err > 0)
        return err;
      if (err)
      {
        m_kc_window= MY_MAX(m_kc_window / 16, 1ULL);
        m_kc_misses++;
        return -1;
      }
      m_kc_whole= false;
      m_kc_prefix.assign(key, key + plen);
      m_kc_lo= v;
      m_kc_hi= v + (longlong) m_kc_window;
      m_kc_window= MY_MIN(m_kc_window * 2, KC_WINDOW_MAX);
    }
    else
    {
      m_kc_misses++;
      return -1;
    }
  }
  m_idx_reading= false;
  query_result.reset();
  current_chunk.reset();
  m_lo_flag= HA_READ_KEY_EXACT;
  m_lo_len= len;
  m_lo_key.assign(key, key + len);
  ulong h= key_hashnr(ki, parts, m_lo_key.data());
  auto range= std::equal_range(m_kc_rows.begin(), m_kc_rows.end(),
                               Kc_row{h, 0, 0});
  m_kc_it= range.first;
  m_kc_end= range.second;
  m_kc_serving= true;
  return kc_serve_next(buf);
}

static bool art_part_type(const KEY_PART_INFO *kp)
{
  Field *f= kp->field;
  if (!f || (kp->key_part_flag & (HA_BLOB_PART | HA_VAR_LENGTH_PART)) ||
      kp->length != f->key_length())
    return false;
  switch (f->real_type())
  {
  case MYSQL_TYPE_TINY:
  case MYSQL_TYPE_SHORT:
  case MYSQL_TYPE_INT24:
  case MYSQL_TYPE_LONG:
  case MYSQL_TYPE_LONGLONG:
  case MYSQL_TYPE_NEWDATE:
    return true;
  case MYSQL_TYPE_NEWDECIMAL:
    return static_cast<Field_new_decimal *>(f)->precision <= 38;
  default:
    return false;
  }
}

static bool art_key_eligible(const KEY *key, bool primary)
{
  if (key->algorithm == HA_KEY_ALG_FULLTEXT ||
      key->algorithm == HA_KEY_ALG_RTREE || !key->user_defined_key_parts)
    return false;
  for (uint j= 0; j < key->user_defined_key_parts; j++)
  {
    const KEY_PART_INFO *kp= key->key_part + j;
    if (!art_part_type(kp) || (!primary && kp->field->real_maybe_null()))
      return false;
  }
  return true;
}

static std::string art_index_name(const std::string &table, const KEY *key,
                                  bool primary)
{
  return table + "__mdb_" +
         (primary ? std::string("pk")
                  : "k_" + std::string(key->name.str, key->name.length));
}

static bool art_part_value(const KEY_PART_INFO *kp, const uchar *v,
                           duckdb::Value &out)
{
  Field *f= kp->field;
  switch (f->real_type())
  {
  case MYSQL_TYPE_TINY:
  case MYSQL_TYPE_SHORT:
  case MYSQL_TYPE_INT24:
  case MYSQL_TYPE_LONG:
  case MYSQL_TYPE_LONGLONG: {
    longlong iv= f->val_int(v);
    out= (f->flags & UNSIGNED_FLAG) ? duckdb::Value::UBIGINT((uint64_t) iv)
                                    : duckdb::Value::BIGINT((int64_t) iv);
    return true;
  }
  case MYSQL_TYPE_NEWDATE:
  case MYSQL_TYPE_NEWDECIMAL: {
    char buf[DECIMAL_MAX_STR_LENGTH + 1];
    String str(buf, sizeof(buf), &my_charset_latin1);
    f->val_str(&str, v);
    if (f->real_type() == MYSQL_TYPE_NEWDATE && zero_date_part(str))
      return false;
    out= duckdb::Value(std::string(str.ptr(), str.length()));
    return true;
  }
  default:
    return false;
  }
}

namespace myduck
{
void count_select_pushdown() { srv_duckdb_status.duckdb_select_pushdowns++; }

bool key_has_index(const TABLE *table, uint keyno)
{
  bool primary= keyno == table->s->primary_key;
  return keyno < table->s->keys &&
         art_key_eligible(table->key_info + keyno, primary);
}

}

namespace myduck
{
bool key_rows_ready(duckdb::ClientContext &context, const std::string &schema,
                    const std::string &table, const std::string &index,
                    const std::vector<uint> &key_columns)
{
  bool ready= false;
  try
  {
    context.RunFunctionInTransaction(
        [&]() {
          auto entry= myduck::find_table_entry(context, schema, table);
          if (!entry || entry->type != duckdb::CatalogType::TABLE_ENTRY ||
              !entry->Cast<duckdb::TableCatalogEntry>().IsDuckTable())
            return;
          auto &storage= entry->Cast<duckdb::DuckTableEntry>().GetStorage();
          auto &transaction=
              duckdb::DuckTransaction::Get(context, entry->ParentCatalog());
          if (duckdb::LocalStorage::Get(transaction).Find(storage))
            return;
          for (auto ie : storage.GetDataTableInfo()->GetIndexes().IndexEntries())
          {
            auto handle= ie->GetReadHandle<duckdb::Index>();
            const duckdb::Index &idx= *handle.operator->();
            auto &ids= idx.GetColumnIds();
            if (idx.GetIndexType() == duckdb::ART::TYPE_NAME &&
                idx.GetIndexName() == duckdb::Identifier(index) &&
                ids.size() == key_columns.size() &&
                std::equal(ids.begin(), ids.end(), key_columns.begin()))
              ready= true;
          }
        },
        false);
  }
  catch (std::exception &)
  {
    return false;
  }
  return ready;
}

int key_row_change(duckdb::ClientContext &context, const Key_row_change &c,
                   std::string &error)
{
  Index_scan scan;
  scan.schema= c.schema;
  scan.table= c.table;
  scan.index= c.index;
  scan.key_columns= c.key_columns;
  scan.eq= c.key;
  std::vector<uint> scan_cols(c.key_columns);
  scan_cols.push_back(INDEX_SCAN_ROWID);
  duckdb::DataChunk found;
  if (index_scan(context, scan, scan_cols, c.column_names, found))
    return -1;
  duckdb::row_t rid= 0;
  idx_t matches= 0;
  for (idx_t r= 0; r < found.size(); r++)
  {
    bool same= true;
    for (idx_t k= 0; k < c.key_columns.size() && same; k++)
    {
      duckdb::Value v;
      same= c.old_value(c.key_columns[k], found.data[k].GetType(), v) &&
            !v.IsNull() && found.GetValue(k, r) == v;
    }
    if (!same)
      continue;
    rid= found.GetValue(c.key_columns.size(), r).GetValue<int64_t>();
    matches++;
  }
  if (matches != 1)
    return -1;
  bool writing= false;
  bool done= false;
  try
  {
    context.RunFunctionInTransaction([&]() {
      duckdb::DataTable *sp= nullptr;
      duckdb::DuckTableEntry *dtp= nullptr;
      duckdb::vector<duckdb::unique_ptr<duckdb::BoundConstraint>> bound;
      duckdb::vector<duckdb::PhysicalIndex> phys;
      duckdb::DataChunk updates;
      duckdb::unique_ptr<duckdb::TableUpdateState> upd_state;
      duckdb::unique_ptr<duckdb::TableDeleteState> del_state;
      duckdb::unique_ptr<duckdb::StorageLockKey> vacuum_lock;
      try
      {
        auto entry= myduck::find_table_entry(context, c.schema, c.table);
        if (!entry || entry->type != duckdb::CatalogType::TABLE_ENTRY ||
            !entry->Cast<duckdb::TableCatalogEntry>().IsDuckTable())
          return;
        auto &dt= entry->Cast<duckdb::DuckTableEntry>();
        auto &columns= dt.GetColumns();
        idx_t ncols= c.column_names.size();
        if (columns.LogicalColumnCount() != ncols ||
            columns.PhysicalColumnCount() != ncols)
          return;
        for (idx_t i= 0; i < ncols; i++)
          if (!duckdb::StringUtil::CIEquals(
                  columns.GetColumn(duckdb::LogicalIndex(i))
                      .Name()
                      .GetIdentifierName(),
                  c.column_names[i]))
            return;
        for (auto &con : dt.GetConstraints())
        {
          if (con->type != duckdb::ConstraintType::NOT_NULL)
            return;
          bound.push_back(duckdb::make_uniq<duckdb::BoundNotNullConstraint>(
              columns.LogicalToPhysical(
                  con->Cast<duckdb::NotNullConstraint>().index)));
        }
        auto &storage= dt.GetStorage();
        if (!storage.IsMainTable())
          return;
        auto &transaction= duckdb::DuckTransaction::Get(context, dt.catalog);
        if (duckdb::LocalStorage::Get(transaction).Find(storage))
          return;
        vacuum_lock= duckdb::DuckTransactionManager::Get(storage.GetAttached())
                         .SharedVacuumLock();
        {
          duckdb::vector<duckdb::StorageIndex> key_ids;
          duckdb::vector<duckdb::LogicalType> key_types;
          for (uint k : c.key_columns)
          {
            auto &col= columns.GetColumn(duckdb::LogicalIndex(k));
            key_ids.emplace_back(col.Physical().index);
            key_types.push_back(col.Type());
          }
          duckdb::DataChunk cur;
          cur.Initialize(duckdb::Allocator::Get(context), key_types, 1);
          duckdb::Vector rv(duckdb::LogicalType::ROW_TYPE, 1);
          duckdb::FlatVector::GetDataMutable<duckdb::row_t>(rv)[0]= rid;
          duckdb::ColumnFetchState fetch_state;
          storage.Fetch(transaction, cur, key_ids, rv, 1, fetch_state);
          if (cur.size() != 1)
            return;
          for (idx_t k= 0; k < c.key_columns.size(); k++)
          {
            duckdb::Value v;
            if (!c.old_value(c.key_columns[k], key_types[k], v) ||
                v.IsNull() || cur.GetValue(k, 0) != v)
              return;
          }
        }
        auto &info= *storage.GetDataTableInfo();
        info.BindIndexes(context, duckdb::ART::TYPE_NAME);
        for (auto ie : info.GetIndexes().IndexEntries())
        {
          if (ie->GetBindState() != duckdb::IndexBindState::BOUND)
            return;
          auto handle= ie->GetReadHandle<duckdb::Index>();
          if (handle->GetIndexType() != duckdb::ART::TYPE_NAME)
            return;
        }
        auto &db= dt.ParentCatalog().GetAttached();
        if (db.IsReadOnly())
          return;
        duckdb::MetaTransaction::Get(context).ModifyDatabase(
            db, c.update ? duckdb::DatabaseModificationType::UPDATE_DATA
                         : duckdb::DatabaseModificationType::DELETE_DATA);
        if (c.update)
        {
          auto required= info.GetIndexes().GetIndexedColumns();
          duckdb::vector<duckdb::LogicalType> types;
          for (uint col_no : c.set_columns)
          {
            auto &col= columns.GetColumn(duckdb::LogicalIndex(col_no));
            if (required.count(col_no) || !col.Type().SupportsRegularUpdate())
              return;
            phys.push_back(col.Physical());
            types.push_back(col.Type());
          }
          updates.Initialize(duckdb::Allocator::Get(context), types, 1);
          for (idx_t i= 0; i < c.set_columns.size(); i++)
          {
            duckdb::Value v;
            if (!c.new_value(c.set_columns[i], types[i], v))
              return;
            updates.SetValue(i, 0, v);
          }
          updates.SetCardinality(1);
          upd_state= storage.InitializeUpdate(dt, context, bound);
        }
        else
        {
          if (storage.HasUniqueIndexes())
            return;
          del_state= storage.InitializeDelete(dt, context, bound);
        }
        sp= &storage;
        dtp= &dt;
      }
      catch (std::exception &)
      {
        return;
      }
      if (!sp)
        return;
      duckdb::Vector id_vec(duckdb::LogicalType::ROW_TYPE, 1);
      duckdb::FlatVector::GetDataMutable<duckdb::row_t>(id_vec)[0]= rid;
      writing= true;
      if (c.update)
        sp->Update(*upd_state, context, *dtp, id_vec, phys, updates);
      else if (sp->Delete(*del_state, context, *dtp, id_vec, 1) != 1)
      {
        writing= false;
        return;
      }
      done= true;
    });
  }
  catch (std::exception &ex)
  {
    if (!writing)
      return -1;
    error= duckdb::ErrorData(ex).Message();
    return 1;
  }
  return done ? 0 : -1;
}
} // namespace myduck

int ha_duckdb::art_start(myduck::Index_scan &scan)
{
  KEY *ki= table->key_info + active_index;
  bool primary= active_index == table->s->primary_key;
  if (table->s->virtual_fields || !art_key_eligible(ki, primary))
  {
    m_art_off= true;
    return -1;
  }
  scan.schema.assign(table->s->db.str, table->s->db.length);
  scan.table.assign(table->s->table_name.str, table->s->table_name.length);
  scan.index= art_index_name(scan.table, ki, primary);
  for (uint j= 0; j < ki->user_defined_key_parts; j++)
    scan.key_columns.push_back(ki->key_part[j].fieldnr - 1);
  key_select_list();
  std::vector<uint> columns;
  std::vector<std::string> names;
  for (uint i= 0; i < table->s->fields; i++)
  {
    if (!m_proj_active)
      columns.push_back(i);
    Field *f= table->field[i];
    names.emplace_back(f->field_name.str, f->field_name.length);
  }
  if (m_proj_active)
    columns= m_proj;
  auto *ctx= get_duckdb_context(ha_thd());
  auto chunk= std::make_unique<duckdb::DataChunk>();
  int r= myduck::index_scan(*ctx->get_connection().context, scan, columns,
                            names, *chunk);
  if (r == -2)
    m_art_off= true;
  if (r)
    return -1;
  m_idx_reading= false;
  query_result.reset();
  current_chunk.reset();
  m_art_chunk= std::move(chunk);
  m_art_reader.reset(*m_art_chunk);
  m_art_row= 0;
  m_art_serving= true;
  srv_duckdb_status.duckdb_index_lookups++;
  return 0;
}

int ha_duckdb::art_lookup(uchar *buf, const uchar *key,
                          key_part_map keypart_map)
{
  if (m_art_off)
    return -1;
  KEY *ki= table->key_info + active_index;
  uint parts= my_count_bits(keypart_map);
  if (!parts || parts > ki->user_defined_key_parts ||
      keypart_map != (((key_part_map) 1 << parts) - 1))
    return -1;
  myduck::Index_scan scan;
  uint off= 0;
  for (uint j= 0; j < parts; j++)
  {
    const KEY_PART_INFO *kp= ki->key_part + j;
    if (kp->null_bit && key[off])
      return -1;
    duckdb::Value v;
    if (!art_part_type(kp) ||
        !art_part_value(kp, key + off + (kp->null_bit ? 1 : 0), v))
      return -1;
    scan.eq.push_back(std::move(v));
    off+= kp->store_length;
  }
  if (art_start(scan))
    return -1;
  m_lo_flag= HA_READ_KEY_EXACT;
  m_lo_len= off;
  m_lo_key.assign(key, key + off);
  return art_serve_next(buf);
}

int ha_duckdb::art_range(const key_range *start_key, const key_range *end_key)
{
  if (m_art_off)
    return -1;
  KEY *ki= table->key_info + active_index;
  if (!end_key && start_key &&
      (start_key->flag == HA_READ_KEY_EXACT ||
       start_key->flag == HA_READ_PREFIX))
    end_key= start_key;
  uint lo_len= start_key ? start_key->length : 0;
  uint hi_len= end_key ? end_key->length : 0;
  myduck::Index_scan scan;
  uint off= 0;
  for (uint j= 0; j < ki->user_defined_key_parts; j++)
  {
    const KEY_PART_INFO *kp= ki->key_part + j;
    bool has_lo= off + kp->store_length <= lo_len;
    bool has_hi= off + kp->store_length <= hi_len;
    if (!has_lo && !has_hi)
      break;
    if (!art_part_type(kp))
      return -1;
    uint skip= kp->null_bit ? 1 : 0;
    if ((has_lo && skip && start_key->key[off]) ||
        (has_hi && skip && end_key->key[off]))
      return -1;
    duckdb::Value lo, hi;
    if ((has_lo && !art_part_value(kp, start_key->key + off + skip, lo)) ||
        (has_hi && !art_part_value(kp, end_key->key + off + skip, hi)))
      return -1;
    if (has_lo && has_hi &&
        !memcmp(start_key->key + off, end_key->key + off, kp->store_length))
    {
      scan.eq.push_back(std::move(lo));
      off+= kp->store_length;
      continue;
    }
    if (has_lo)
      scan.lo= std::move(lo);
    if (has_hi)
      scan.hi= std::move(hi);
    break;
  }
  if (art_start(scan))
    return -1;
  m_lo_len= 0;
  m_lo_flag= start_key ? start_key->flag : HA_READ_KEY_OR_NEXT;
  if (start_key)
  {
    m_lo_len= start_key->length;
    m_lo_key.assign(start_key->key, start_key->key + m_lo_len);
  }
  return 0;
}

int ha_duckdb::art_serve_next(uchar *buf)
{
  while (m_art_chunk && m_art_row < m_art_chunk->size())
  {
    store_chunk_row(buf, *m_art_chunk, m_art_reader, m_art_row++, false);
    if (key_row_in_range())
      return 0;
  }
  m_art_serving= false;
  return HA_ERR_END_OF_FILE;
}

int ha_duckdb::key_write(const uchar *old_row, const uchar *new_row)
{
  THD *thd= ha_thd();
  if (table->s->primary_key == MAX_KEY ||
      table->s->virtual_fields || myduck::thd_is_row_injection(thd) ||
      !myduck::key_has_index(table, table->s->primary_key))
    return -1;
  auto *ctx= get_duckdb_context(thd);
  if (!ctx->appenders_idle())
    return -1;
  uint nfields= table->s->fields;
  KEY *pk= table->key_info + table->s->primary_key;
  myduck::Key_row_change c;
  c.schema.assign(table->s->db.str, table->s->db.length);
  c.table.assign(table->s->table_name.str, table->s->table_name.length);
  c.index= art_index_name(c.table, pk, true);
  for (uint i= 0; i < nfields; i++)
    c.column_names.emplace_back(table->field[i]->field_name.str,
                                table->field[i]->field_name.length);
  for (uint j= 0; j < pk->user_defined_key_parts; j++)
  {
    KEY_PART_INFO *kp= pk->key_part + j;
    duckdb::Value v;
    if (kp->key_part_flag & HA_PART_KEY_SEG ||
        kp->length != kp->field->key_length() ||
        !art_part_value(kp, kp->field->ptr_in_record(old_row), v))
      return -1;
    c.key_columns.push_back(kp->fieldnr - 1);
    c.key.push_back(std::move(v));
  }
  if (new_row)
  {
    if (m_set_query != thd_query_id(thd) || m_set_cols.size() != nfields)
      return -1;
    bool changed= calc_row_difference(old_row, new_row, table);
    for (uint i= 0; i < nfields; i++)
      if (m_set_cols[i] || (changed && bitmap_is_set(&table->tmp_set, i)))
        c.set_columns.push_back(i);
    bitmap_clear_all(&table->tmp_set);
    if (c.set_columns.empty())
      return -1;
    for (uint k= 0; k < table->s->keys; k++)
    {
      KEY *key= table->key_info + k;
      if (k != table->s->primary_key && !(key->flags & HA_NOSAME))
        continue;
      for (uint j= 0; j < key->user_defined_key_parts; j++)
        if (std::find(c.set_columns.begin(), c.set_columns.end(),
                      (uint) key->key_part[j].fieldnr - 1) !=
            c.set_columns.end())
          return -1;
    }
  }
  int ret= duckdb_group_barrier(thd, false);
  if (ret)
    return ret;
  auto value_of= [this](const uchar *row) {
    my_ptrdiff_t off= row - table->record[0];
    return [this, off](uint col, const duckdb::LogicalType &type,
                       duckdb::Value &out) {
      Field *f= table->field[col];
      f->move_field_offset(off);
      bool ok= DeltaAppender::field_value(f, type, out);
      f->move_field_offset(-off);
      return ok;
    };
  };
  c.update= new_row != nullptr;
  c.old_value= value_of(old_row);
  if (new_row)
    c.new_value= value_of(new_row);
  std::string error;
  ret= myduck::key_row_change(*ctx->get_connection().context, c, error);
  if (ret < 0)
    return -1;
  if (ret)
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_DML_ERROR, error.c_str(),
             "DuckDB");
    return HA_DUCKDB_DML_ERROR;
  }
  if (new_row)
    srv_duckdb_status.duckdb_rows_update_by_key++;
  else
    srv_duckdb_status.duckdb_rows_delete_by_key++;
  return 0;
}

int ha_duckdb::index_read_map(uchar *buf, const uchar *key,
                              key_part_map keypart_map,
                              enum ha_rkey_function find_flag)
{
  DBUG_ENTER("ha_duckdb::index_read_map");
  end_range= nullptr;
  m_kc_serving= false;
  m_art_serving= false;
  if (key && find_flag == HA_READ_KEY_EXACT)
  {
    int kc= kc_lookup(buf, key, keypart_map);
    if (kc < 0)
      kc= art_lookup(buf, key, keypart_map);
    if (kc >= 0)
      DBUG_RETURN(kc == HA_ERR_END_OF_FILE ? HA_ERR_KEY_NOT_FOUND : kc);
  }
  int err= key_lookup(key, keypart_map, find_flag, nullptr,
                      find_flag != HA_READ_KEY_EXACT &&
                          find_flag != HA_READ_PREFIX);
  if (err)
    DBUG_RETURN(err);
  err= next_in_key_range(buf);
  if (err == HA_ERR_END_OF_FILE)
    err= HA_ERR_KEY_NOT_FOUND;
  DBUG_RETURN(err);
}

int ha_duckdb::index_next(uchar *buf)
{
  DBUG_ENTER("ha_duckdb::index_next");
  DBUG_RETURN(next_in_key_range(buf));
}

int ha_duckdb::read_range_first(const key_range *start_key,
                                const key_range *end_key, bool eq_range_arg,
                                bool sorted)
{
  DBUG_ENTER("ha_duckdb::read_range_first");
  eq_range= eq_range_arg;
  set_end_range(end_key);
  range_key_part= table->key_info[active_index].key_part;
  m_kc_serving= false;
  m_art_serving= false;
  bool point= start_key && end_key && eq_range_arg &&
               start_key->flag == HA_READ_KEY_EXACT &&
               start_key->keypart_map == end_key->keypart_map &&
               start_key->length == end_key->length &&
               !memcmp(start_key->key, end_key->key, start_key->length);
  int err= (start_key && start_key->flag != HA_READ_KEY_EXACT &&
            start_key->flag != HA_READ_PREFIX &&
            start_key->flag != HA_READ_KEY_OR_NEXT &&
            start_key->flag != HA_READ_AFTER_KEY) ||
                   (sorted && !point)
               ? -1
               : art_range(start_key, end_range);
  if (err)
    err= start_key ? key_lookup(start_key->key, start_key->keypart_map,
                                start_key->flag, end_range, sorted)
                   : key_lookup(nullptr, 0, HA_READ_KEY_OR_NEXT, end_range,
                                sorted);
  if (!err)
    err= next_in_key_range(table->record[0]);
  table->status= err ? STATUS_NOT_FOUND : 0;
  DBUG_RETURN(err);
}

int ha_duckdb::read_range_next()
{
  DBUG_ENTER("ha_duckdb::read_range_next");
  int err= next_in_key_range(table->record[0]);
  table->status= err ? STATUS_NOT_FOUND : 0;
  DBUG_RETURN(err);
}

bool ha_duckdb::mrr_batchable(uint keyno) const
{
  return (index_flags(keyno, 0, true) & HA_READ_RANGE) != 0;
}

ha_rows ha_duckdb::multi_range_read_info_const(uint keyno, RANGE_SEQ_IF *seq,
                                               void *seq_init_param,
                                               uint n_ranges, uint *bufsz,
                                               uint *flags, ha_rows limit,
                                               Cost_estimate *cost)
{
  bool own= !(*flags & HA_MRR_USE_DEFAULT_IMPL) && mrr_batchable(keyno);
  if (own)
  {
    KEY_MULTI_RANGE range;
    uint count= 0, wide= 0;
    range_seq_t it= seq->init(seq_init_param, n_ranges, *flags);
    while (!seq->next(it, &range))
    {
      count++;
      if (!(range.range_flag & EQ_RANGE) || (range.range_flag & GEOM_FLAG))
        wide++;
    }
    own= (!wide || count <= MRR_UNION_MAX) &&
         !(count <= ART_MRR_MAX && myduck::key_has_index(table, keyno));
  }
  ha_rows rows= handler::multi_range_read_info_const(
      keyno, seq, seq_init_param, n_ranges, bufsz, flags, limit, cost);
  if (rows == HA_POS_ERROR || !own)
    return rows;
  *flags&= ~(HA_MRR_USE_DEFAULT_IMPL | HA_MRR_SORTED);
  cost->index_cost= keyread_time(keyno, 1, rows, 0);
  cost->limit_cost= MY_MIN(cost->limit_cost, cost->total_cost());
  return rows;
}

ha_rows ha_duckdb::multi_range_read_info(uint keyno, uint n_ranges, uint keys,
                                         uint key_parts, uint *bufsz,
                                         uint *flags, Cost_estimate *cost)
{
  bool own= !(*flags & HA_MRR_USE_DEFAULT_IMPL) && mrr_batchable(keyno) &&
             !(n_ranges <= ART_MRR_MAX && myduck::key_has_index(table, keyno));
  ha_rows rows= handler::multi_range_read_info(keyno, n_ranges, keys,
                                               key_parts, bufsz, flags, cost);
  if (rows == HA_POS_ERROR || !own)
    return rows;
  *flags&= ~(HA_MRR_USE_DEFAULT_IMPL | HA_MRR_SORTED);
  cost->index_cost= keyread_time(keyno, 1, keys, 0);
  return rows;
}

int ha_duckdb::multi_range_read_init(RANGE_SEQ_IF *seq, void *seq_init_param,
                                     uint n_ranges, uint mode,
                                     HANDLER_BUFFER *buf)
{
  DBUG_ENTER("ha_duckdb::multi_range_read_init");
  m_kc_serving= false;
  m_art_serving= false;
  m_mrr_ranges.clear();
  m_mrr_hash.clear();
  m_mrr_branches.clear();
  m_mrr_match.clear();
  m_mrr_match_pos= 0;
  m_mrr_range_pos= 0;
  m_mrr_in_range= false;
  m_mrr_own= !(mode & (HA_MRR_USE_DEFAULT_IMPL | HA_MRR_SORTED)) &&
             mrr_batchable(active_index);
  if (!m_mrr_own)
    DBUG_RETURN(handler::multi_range_read_init(seq, seq_init_param, n_ranges,
                                               mode, buf));
  m_mrr_no_assoc= mode & HA_MRR_NO_ASSOCIATION;
  KEY_MULTI_RANGE range;
  range_seq_t it= seq->init(seq_init_param, n_ranges, mode);
  bool points= true;
  while (!seq->next(it, &range))
  {
    Mrr_range r;
    if (range.start_key.keypart_map)
      r.lo.assign(range.start_key.key,
                  range.start_key.key + range.start_key.length);
    if (range.end_key.keypart_map)
      r.hi.assign(range.end_key.key, range.end_key.key + range.end_key.length);
    r.lo_flag= range.start_key.flag;
    r.hi_flag= range.end_key.flag;
    r.lo_map= range.start_key.keypart_map;
    r.hi_map= range.end_key.keypart_map;
    r.range_flag= range.range_flag;
    r.ptr= range.ptr;
    if (!(r.range_flag & EQ_RANGE) || (r.range_flag & GEOM_FLAG) ||
        r.lo.empty() || r.lo_map != r.hi_map ||
        (!m_mrr_ranges.empty() && r.lo_map != m_mrr_ranges[0].lo_map))
      points= false;
    m_mrr_ranges.push_back(std::move(r));
  }
  m_mrr_points= points;
  if (points)
  {
    std::unordered_map<std::string, uint> seen;
    for (uint i= 0; i < m_mrr_ranges.size(); i++)
    {
      std::string img((const char *) m_mrr_ranges[i].lo.data(),
                      m_mrr_ranges[i].lo.size());
      auto ins= seen.emplace(std::move(img), (uint) m_mrr_branches.size());
      if (ins.second)
        m_mrr_branches.emplace_back();
      m_mrr_branches[ins.first->second].push_back(i);
    }
  }
  else
    for (uint i= 0; i < m_mrr_ranges.size(); i++)
      m_mrr_branches.push_back({i});
  m_mrr_union= m_mrr_branches.size() <= MRR_UNION_MAX;
  if (points && m_mrr_union)
  {
    KEY *key_info= table->key_info + active_index;
    uint parts= my_count_bits(m_mrr_ranges[0].lo_map);
    for (uint i= 0; i < parts && i < key_info->user_defined_key_parts; i++)
    {
      const KEY_PART_INFO *kp= key_info->key_part + i;
      if (kp->field->has_charset() &&
          !(kp->field->charset()->state & MY_CS_BINSORT))
        m_mrr_union= false;
    }
  }
  m_mrr_per_range= !m_mrr_union && !points;
  if (m_mrr_ranges.empty() || m_mrr_per_range)
    DBUG_RETURN(0);
  DBUG_RETURN(mrr_start_query());
}

int ha_duckdb::mrr_start_query()
{
  KEY *key_info= table->key_info + active_index;
  if (m_mrr_union)
  {
    std::string query;
    std::string cols= key_select_list();
    for (uint b= 0; b < m_mrr_branches.size(); b++)
    {
      const Mrr_range &r= m_mrr_ranges[m_mrr_branches[b][0]];
      std::string w= key_range_where(
          key_info, r.lo.empty() ? nullptr : r.lo.data(), (uint) r.lo.size(),
          r.lo.empty() ? HA_READ_KEY_OR_NEXT : r.lo_flag,
          r.hi.empty() ? nullptr : r.hi.data(), (uint) r.hi.size(), r.hi_flag);
      if (b)
        query+= " UNION ALL ";
      query+= "SELECT " + cols + ", " + std::to_string(b) + " FROM " +
               key_query_table();
      if (!w.empty())
        query+= " WHERE " + w;
    }
    return start_key_query(query, true, m_proj_active);
  }
  m_mrr_parts= my_count_bits(m_mrr_ranges[0].lo_map);
  m_mrr_key_len= (uint) m_mrr_ranges[0].lo.size();
  m_mrr_keybuf.resize(m_mrr_key_len);
  for (uint b= 0; b < m_mrr_branches.size(); b++)
    m_mrr_hash.emplace(
        key_hashnr(key_info, m_mrr_parts,
                   m_mrr_ranges[m_mrr_branches[b][0]].lo.data()),
        b);
  std::string where;
  uint off= 0;
  for (uint p= 0; p < m_mrr_parts; p++)
  {
    KEY_PART_INFO *kp= key_info->key_part + p;
    uint skip= kp->null_bit ? 1 : 0;
    std::set<std::string> lits;
    bool has_null= false, pushed= true, text= false;
    for (auto &br : m_mrr_branches)
    {
      const uchar *v= m_mrr_ranges[br[0]].lo.data() + off;
      if (skip && *v)
      {
        has_null= true;
        continue;
      }
      std::string lit;
      int kind= key_part_value(lit, kp, v + skip);
      if (!kind)
      {
        pushed= false;
        break;
      }
      text= kind < 0;
      lits.insert(kind < 0 ? "'" + lit + "'" : lit);
    }
    off+= kp->store_length;
    if (!pushed)
      continue;
    std::string col= quote_duckdb_identifier(std::string(
        kp->field->field_name.str, kp->field->field_name.length));
    std::string c;
    if (!lits.empty())
    {
      c= text ? "mdb_collate_in(" + col + ", " +
                    std::to_string(kp->field->charset()->number)
              : col + " IN (";
      bool first= !text;
      for (auto &l : lits)
      {
        c+= first ? "" : ", ";
        c+= l;
        first= false;
      }
      c+= ")";
    }
    if (has_null)
      c+= (c.empty() ? "" : " OR ") + col + " IS NULL";
    where+= (where.empty() ? "(" : " AND (") + c + ")";
  }
  return run_key_query(where, false);
}

bool ha_duckdb::mrr_row_in_range(const Mrr_range &r)
{
  KEY_PART_INFO *kp= table->key_info[active_index].key_part;
  if (!r.lo.empty())
  {
    int c= key_cmp(kp, r.lo.data(), (uint) r.lo.size());
    if (r.lo_flag == HA_READ_KEY_EXACT || r.lo_flag == HA_READ_PREFIX)
    {
      if (c)
        return false;
    }
    else if (r.lo_flag == HA_READ_AFTER_KEY ? c <= 0 : c < 0)
      return false;
  }
  if (!r.hi.empty())
  {
    int c= key_cmp(kp, r.hi.data(), (uint) r.hi.size());
    if (r.hi_flag == HA_READ_BEFORE_KEY ? c >= 0 : c > 0)
      return false;
  }
  return true;
}

void ha_duckdb::mrr_match_row()
{
  m_mrr_match.clear();
  m_mrr_match_pos= 0;
  KEY *key_info= table->key_info + active_index;
  if (m_mrr_union)
  {
    m_have_rowid= false;
    if (m_cur_rowid < 0 || (size_t) m_cur_rowid >= m_mrr_branches.size())
      return;
    auto &br= m_mrr_branches[(size_t) m_cur_rowid];
    if (m_mrr_points)
    {
      if (mrr_row_in_range(m_mrr_ranges[br[0]]))
        m_mrr_match= br;
    }
    else
      for (uint i : br)
        if (mrr_row_in_range(m_mrr_ranges[i]))
          m_mrr_match.push_back(i);
  }
  else
  {
    key_copy(m_mrr_keybuf.data(), table->record[0], key_info, m_mrr_key_len);
    auto range= m_mrr_hash.equal_range(
        key_hashnr(key_info, m_mrr_parts, m_mrr_keybuf.data()));
    for (auto it= range.first; it != range.second; ++it)
    {
      auto &br= m_mrr_branches[it->second];
      if (!key_buf_cmp(key_info, m_mrr_parts, m_mrr_keybuf.data(),
                       m_mrr_ranges[br[0]].lo.data()))
        m_mrr_match.insert(m_mrr_match.end(), br.begin(), br.end());
    }
  }
  if (m_mrr_no_assoc && m_mrr_match.size() > 1)
    m_mrr_match.resize(1);
}

int ha_duckdb::mrr_next_per_range(range_id_t *range_info)
{
  for (;;)
  {
    int err;
    if (m_mrr_in_range)
      err= read_range_next();
    else
    {
      if (m_mrr_range_pos >= m_mrr_ranges.size())
        return HA_ERR_END_OF_FILE;
      Mrr_range &r= m_mrr_ranges[m_mrr_range_pos];
      key_range lo, hi;
      lo.key= r.lo.data();
      lo.length= (uint) r.lo.size();
      lo.keypart_map= r.lo_map;
      lo.flag= r.lo_flag;
      hi.key= r.hi.data();
      hi.length= (uint) r.hi.size();
      hi.keypart_map= r.hi_map;
      hi.flag= r.hi_flag;
      m_mrr_in_range= true;
      err= read_range_first(r.lo.empty() ? nullptr : &lo,
                            r.hi.empty() ? nullptr : &hi,
                            MY_TEST(r.range_flag & EQ_RANGE), false);
    }
    if (!err)
    {
      *range_info= m_mrr_ranges[m_mrr_range_pos].ptr;
      return 0;
    }
    if (err != HA_ERR_END_OF_FILE)
      return err;
    m_mrr_in_range= false;
    m_mrr_range_pos++;
  }
}

int ha_duckdb::multi_range_read_next(range_id_t *range_info)
{
  int err= mrr_next(range_info);
  table->status= err ? STATUS_NOT_FOUND : 0;
  return err;
}

int ha_duckdb::mrr_next(range_id_t *range_info)
{
  DBUG_ENTER("ha_duckdb::mrr_next");
  if (!m_mrr_own)
    DBUG_RETURN(handler::multi_range_read_next(range_info));
  if (m_mrr_per_range)
    DBUG_RETURN(mrr_next_per_range(range_info));
  if (m_mrr_ranges.empty() || !m_idx_reading || !query_result)
    DBUG_RETURN(HA_ERR_END_OF_FILE);
  for (;;)
  {
    if (m_mrr_match_pos < m_mrr_match.size())
    {
      if (m_mrr_match_pos)
      {
        store_chunk_row(table->record[0], *current_chunk, m_reader,
                        current_row_index - 1, m_mrr_union);
        m_have_rowid= false;
      }
      *range_info= m_mrr_ranges[m_mrr_match[m_mrr_match_pos++]].ptr;
      DBUG_RETURN(0);
    }
    int err= fetch_row(table->record[0]);
    if (err)
      DBUG_RETURN(err);
    mrr_match_row();
  }
}

int ha_duckdb::index_prev(uchar *)
{
  DBUG_ENTER("ha_duckdb::index_prev");
  DBUG_RETURN(HA_ERR_WRONG_COMMAND);
}

int ha_duckdb::index_first(uchar *)
{
  DBUG_ENTER("ha_duckdb::index_first");
  DBUG_RETURN(HA_ERR_WRONG_COMMAND);
}

int ha_duckdb::index_last(uchar *)
{
  DBUG_ENTER("ha_duckdb::index_last");
  DBUG_RETURN(HA_ERR_WRONG_COMMAND);
}

/* ----- Table scan (rnd_*) ----- */

int ha_duckdb::rnd_init(bool)
{
  DBUG_ENTER("ha_duckdb::rnd_init");
  THD *thd= ha_thd();

  if (!table || !table->s)
    DBUG_RETURN(HA_ERR_INTERNAL_ERROR);

  if (table->s->primary_key == MAX_KEY && myduck::thd_is_row_injection(thd))
  {
    int ret= duckdb_register_trx(thd);
    if (ret)
      DBUG_RETURN(ret);
    if (duckdb_group_barrier(thd, false))
      DBUG_RETURN(HA_DUCKDB_DML_ERROR);
  }

  int err= prepare_read();
  if (err)
    DBUG_RETURN(err);

  m_scan_pending= true;
  m_scan_where.clear();
  m_scan_rowid= table->s->primary_key == MAX_KEY;
  if (table->s->primary_key == MAX_KEY && myduck::thd_is_row_injection(thd))
    build_before_image_where();

  DBUG_RETURN(0);
}

int ha_duckdb::prepare_read()
{
  THD *thd= ha_thd();
  auto *ctx= get_duckdb_context(thd);
  if (par_grouping(thd) &&
      apply_writer.uncommitted(
          std::string(table->s->db.str, table->s->db.length),
          std::string(table->s->table_name.str, table->s->table_name.length)) &&
      duckdb_par_barrier(thd, ctx, false))
    return HA_ERR_INTERNAL_ERROR;
  std::string error_msg;
  if (ctx->flush_appenders(error_msg))
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_APPEND_ERROR,
             error_msg.c_str(), "DuckDB");
    return HA_DUCKDB_APPEND_ERROR;
  }

  query_result.reset();
  current_chunk.reset();
  current_row_index= 0;
  m_have_rowid= false;
  m_scan_rowid= false;
  m_paged= false;
  m_proj_active= false;

  unsigned long long qid= thd_query_id(ha_thd());
  if (m_set_query != qid)
  {
    m_set_query= qid;
    m_set_cols.assign(table->s->fields, false);
    for (uint i= 0; i < table->s->fields; i++)
      m_set_cols[i]= bitmap_is_set(table->write_set, i);
  }

  init_row_reader();

  for (auto *field= table->field; *field; ++field)
    bitmap_set_bit(table->write_set, (*field)->field_index);

  return 0;
}

void ha_duckdb::init_row_reader()
{
  m_null_fill.assign(table->s->null_bytes, 0xFF);
  for (Field **f= table->field; *f; f++)
  {
    if ((*f)->real_type() == MYSQL_TYPE_BIT)
    {
      m_null_fill.clear();
      break;
    }
    if ((*f)->null_ptr)
      m_null_fill[(*f)->null_ptr - table->record[0]]&= ~(*f)->null_bit;
  }
}

void ha_duckdb::build_before_image_where()
{
  for (uint i= 0; i < table->s->fields; i++)
  {
    Field *field= table->field[i];
    std::string cond= quote_duckdb_identifier(
        std::string(field->field_name.str, field->field_name.length));
    if (field->is_null())
      cond+= " IS NULL";
    else
    {
      switch (field->real_type())
      {
      case MYSQL_TYPE_TINY:
      case MYSQL_TYPE_SHORT:
      case MYSQL_TYPE_INT24:
      case MYSQL_TYPE_LONG:
      case MYSQL_TYPE_LONGLONG: {
        String buf;
        field->val_str(&buf);
        cond+= " = ";
        cond.append(buf.ptr(), buf.length());
        break;
      }
      default:
        continue;
      }
    }
    if (!m_scan_where.empty())
      m_scan_where+= " AND ";
    m_scan_where+= cond;
  }
}

int ha_duckdb::start_scan()
{
  m_scan_pending= false;
  m_paged= false;
  m_proj_active= false;
  std::string from= quote_duckdb_identifier(std::string(
                        table->s->db.str, table->s->db.length)) +
                    "." +
                    quote_duckdb_identifier(std::string(
                        table->s->table_name.str,
                        table->s->table_name.length));
  auto *ctx= get_duckdb_context(ha_thd());
  ulonglong est= share ? share->est_rows.load() : 0;
  if (scan_page_rows && (!est || est > scan_page_rows) &&
      !table_has_rowid_column(table))
  {
    std::string local= std::to_string(duckdb::MAX_ROW_ID);
    auto bounds= myduck::duckdb_query(
        ctx->get_connection(),
        "SELECT max(rowid) FILTER (WHERE rowid < " + local +
            "), max(rowid) FILTER (WHERE rowid >= " + local + ") FROM " +
            from);
    if (!bounds->HasError() && bounds->RowCount())
    {
      duckdb::Value committed= bounds->Collection().GetValue(0, 0);
      duckdb::Value own= bounds->Collection().GetValue(1, 0);
      m_paged= true;
      m_page_local= false;
      m_page_next= 0;
      m_page_end= committed.IsNull() ? 0 : committed.GetValue<int64_t>() + 1;
      m_local_end= own.IsNull() ? 0 : own.GetValue<int64_t>() + 1;
      m_page_query= "SELECT *, rowid FROM " + from + " WHERE ";
      if (!m_scan_where.empty())
        m_page_query+= "(" + m_scan_where + ") AND ";
      return run_scan_page();
    }
  }
  std::string query= std::string(m_scan_rowid ? "SELECT *, rowid FROM "
                                              : "SELECT * FROM ") +
                     from;
  if (!m_scan_where.empty())
    query+= " WHERE " + m_scan_where;
  query_result= myduck::duckdb_query(ctx->get_connection(), query);
  if (query_result->HasError())
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_INTERNAL_ERROR,
             query_result->GetError().c_str(), "DuckDB");
    query_result.reset();
    return HA_ERR_INTERNAL_ERROR;
  }
  return 0;
}

int ha_duckdb::run_scan_page()
{
  query_result.reset();
  current_chunk.reset();
  if (!m_page_local && m_page_next >= m_page_end)
  {
    m_page_local= true;
    m_page_next= duckdb::MAX_ROW_ID;
  }
  long long end= m_page_local ? m_local_end : m_page_end;
  if (m_page_next >= end)
    return HA_ERR_END_OF_FILE;
  long long lo= m_page_next;
  long long hi= end - lo > (long long) scan_page_rows
                    ? lo + (long long) scan_page_rows
                    : end;
  m_page_next= hi;
  auto *ctx= get_duckdb_context(ha_thd());
  query_result= myduck::duckdb_query(
      ctx->get_connection(), m_page_query + "rowid >= " + std::to_string(lo) +
                                 " AND rowid < " + std::to_string(hi));
  if (query_result->HasError())
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_INTERNAL_ERROR,
             query_result->GetError().c_str(), "DuckDB");
    query_result.reset();
    return HA_ERR_INTERNAL_ERROR;
  }
  return 0;
}

int ha_duckdb::rnd_end()
{
  DBUG_ENTER("ha_duckdb::rnd_end");
  m_have_rowid= false;
  m_paged= false;
  query_result.reset();
  current_chunk.reset();
  m_scan_pending= false;
  DBUG_RETURN(0);
}

int ha_duckdb::rnd_next(uchar *buf)
{
  DBUG_ENTER("ha_duckdb::rnd_next");

  if (m_scan_pending)
  {
    int err= start_scan();
    if (err)
      DBUG_RETURN(err);
  }

  if (!query_result)
    DBUG_RETURN(HA_ERR_INTERNAL_ERROR);

  DBUG_RETURN(fetch_row(buf));
}

int ha_duckdb::fetch_row(uchar *buf)
{

  try
  {
    /* fetch new chunk when current chunk is empty */
    if (!current_chunk || current_row_index >= current_chunk->size())
    {
      current_chunk.reset();
      current_chunk= query_result->Fetch();

      while (!current_chunk || !current_chunk->size())
      {
        if (query_result->HasError())
        {
          my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_INTERNAL_ERROR,
                   query_result->GetError().c_str(), "DuckDB");
          return HA_ERR_INTERNAL_ERROR;
        }
        if (!m_paged)
          return HA_ERR_END_OF_FILE;
        int err= run_scan_page();
        if (err)
          return err;
        current_chunk= query_result->Fetch();
      }
      current_row_index= 0;
      m_reader.reset(*current_chunk);
    }

    store_chunk_row(buf, *current_chunk, m_reader, current_row_index,
                    m_scan_rowid || m_paged);
    if (m_paged && !m_scan_rowid)
      m_have_rowid= false;
  }
  catch (std::exception &ex)
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_INTERNAL_ERROR, ex.what(), "DuckDB");
    return HA_ERR_INTERNAL_ERROR;
  }
  current_row_index++;
  return 0;
}

void ha_duckdb::store_chunk_row(uchar *buf, duckdb::DataChunk &chunk,
                                DuckdbChunkReader &reader, size_t row,
                                bool rowid)
{
  THD *thd= ha_thd();
  memset(buf, 0, table->s->reclength);
  size_t ncols= chunk.ColumnCount();
  if (rowid)
  {
    ncols--;
    duckdb::Vector &rowids= chunk.data[ncols];
    if (rowids.GetVectorType() == duckdb::VectorType::FLAT_VECTOR &&
        rowids.GetType().id() == duckdb::LogicalTypeId::BIGINT)
      m_cur_rowid= duckdb::FlatVector::GetData<int64_t>(rowids)[row];
    else
      m_cur_rowid= chunk.GetValue(ncols, row).GetValue<int64_t>();
    m_have_rowid= true;
  }

  my_ptrdiff_t diff= buf - table->record[0];
  if (diff)
    for (Field **f= table->field; *f; f++)
      (*f)->move_field_offset(diff);

  /* store the fields of a tuple */
  for (size_t col_idx= 0; col_idx < ncols; ++col_idx)
    reader.store(table->field[m_proj_active ? m_proj[col_idx] : col_idx],
                 col_idx, row, thd);

  if (diff)
    for (Field **f= table->field; *f; f++)
      (*f)->move_field_offset(-diff);

  /* update NULL field tag */
  if (table->s->null_bytes > 0)
  {
    if (diff == 0 && table->null_flags)
      memcpy(buf, table->null_flags, table->s->null_bytes);
    else if (diff == 0)
      memset(buf, 0, table->s->null_bytes);
    for (size_t i= 0; i < m_null_fill.size(); i++)
      buf[i]= (uchar) ((buf[i] & ~m_null_fill[i]) |
                       (table->s->default_values[i] & m_null_fill[i]));
  }
}

void ha_duckdb::position(const uchar *record)
{
  DBUG_ENTER("ha_duckdb::position");
  if (table->s->primary_key != MAX_KEY)
    key_copy(ref, record, table->key_info + table->s->primary_key,
             ref_length);
  DBUG_VOID_RETURN;
}

int ha_duckdb::rnd_pos(uchar *buf, uchar *pos)
{
  DBUG_ENTER("ha_duckdb::rnd_pos");
  uint pk= table->s->primary_key;
  if (pk == MAX_KEY)
    DBUG_RETURN(HA_ERR_WRONG_COMMAND);
  auto saved_result= std::move(query_result);
  auto saved_chunk= std::move(current_chunk);
  DuckdbChunkReader saved_reader= std::move(m_reader);
  size_t saved_row= current_row_index;
  bool saved_reading= m_idx_reading;
  bool saved_scan_rowid= m_scan_rowid;
  bool saved_paged= m_paged;
  bool saved_proj_active= m_proj_active;
  bool saved_kc_serving= m_kc_serving;
  bool saved_art_serving= m_art_serving;
  bool saved_art_off= m_art_off;
  auto saved_art_chunk= std::move(m_art_chunk);
  DuckdbChunkReader saved_art_reader= std::move(m_art_reader);
  size_t saved_art_row= m_art_row;
  auto saved_kc_it= m_kc_it;
  auto saved_kc_end= m_kc_end;
  auto saved_proj= m_proj;
  uint saved_index= active_index;
  auto saved_lo= m_lo_key;
  uint saved_lo_len= m_lo_len;
  enum ha_rkey_function saved_flag= m_lo_flag;
  key_range *saved_end= end_range;
  active_index= pk;
  end_range= nullptr;
  int err= -1;
  if (table_read_only_in_stmt() && myduck::key_has_index(table, pk))
  {
    m_art_off= false;
    err= art_lookup(
        buf, pos,
        ((key_part_map) 1 << table->key_info[pk].user_defined_key_parts) - 1);
  }
  if (err == -1)
  {
    err= key_lookup(pos, HA_WHOLE_KEY, HA_READ_KEY_EXACT, nullptr, false);
    if (!err)
      err= next_in_key_range(buf);
  }
  if (err == HA_ERR_END_OF_FILE)
    err= HA_ERR_KEY_NOT_FOUND;
  query_result= std::move(saved_result);
  current_chunk= std::move(saved_chunk);
  m_reader= std::move(saved_reader);
  current_row_index= saved_row;
  m_idx_reading= saved_reading;
  m_scan_rowid= saved_scan_rowid;
  m_paged= saved_paged;
  m_proj_active= saved_proj_active;
  m_kc_serving= saved_kc_serving;
  m_art_serving= saved_art_serving;
  m_art_off= saved_art_off;
  m_art_chunk= std::move(saved_art_chunk);
  m_art_reader= std::move(saved_art_reader);
  m_art_row= saved_art_row;
  m_kc_it= saved_kc_it;
  m_kc_end= saved_kc_end;
  m_proj= std::move(saved_proj);
  active_index= saved_index;
  m_lo_key= std::move(saved_lo);
  m_lo_len= saved_lo_len;
  m_lo_flag= saved_flag;
  end_range= saved_end;
  DBUG_RETURN(err);
}

/*
  Read-free replication apply. Rows_log_event::find_row() unpacks the
  event's before-image into record[0] before locating the row; with
  HA_PRIMARY_KEY_REQUIRED_FOR_POSITION it locates it through this
  method. DuckDB identifies rows by primary key taken from the record
  itself, so no lookup is needed: report success and leave the
  before-image in record[0].

  Any caller outside of the replication applier (filesort, multi-table
  UPDATE/DELETE) must keep getting an error: faking success there would
  silently corrupt data.
*/
int ha_duckdb::rnd_pos_by_record(uchar *)
{
  DBUG_ENTER("ha_duckdb::rnd_pos_by_record");
  if (!myduck::thd_is_replication_applier(ha_thd()))
    DBUG_RETURN(HA_ERR_WRONG_COMMAND);
  DBUG_RETURN(0);
}

void ha_duckdb::refresh_row_estimate()
{
  ulonglong now= my_interval_timer() / 1000;
  ulonglong last= share->est_time_us.load();
  if (last && now - last < 10000000ULL)
    return;
  share->est_time_us.store(now);
  auto quote= [](const char *str, size_t len) {
    std::string out= "'";
    for (size_t i= 0; i < len; i++)
    {
      if (str[i] == '\'')
        out+= '\'';
      out+= str[i];
    }
    return out + "'";
  };
  std::string query=
      "SELECT estimated_size FROM duckdb_tables() WHERE schema_name = " +
      quote(table->s->db.str, table->s->db.length) +
      " AND table_name = " +
      quote(table->s->table_name.str, table->s->table_name.length);
  auto *ctx= get_duckdb_context(ha_thd());
  auto result= myduck::duckdb_query(ctx->get_connection(), query);
  if (result->HasError() || !result->RowCount())
    return;
  auto v= result->Collection().GetValue(0, 0);
  if (!v.IsNull())
    share->est_rows.store((ulonglong) v.GetValue<int64_t>());
  refresh_key_estimate();
}

void ha_duckdb::refresh_key_estimate()
{
  uint nfields= table->s->fields;
  std::vector<bool> want(nfields);
  for (uint k= 0; k < table->s->keys; k++)
    for (uint j= 0; j < table->key_info[k].user_defined_key_parts; j++)
      want[table->key_info[k].key_part[j].fieldnr - 1]= true;
  std::vector<ulonglong> ndv(nfields, 0);
  std::string schema(table->s->db.str, table->s->db.length);
  std::string tname(table->s->table_name.str, table->s->table_name.length);
  auto *ctx= get_duckdb_context(ha_thd());
  myduck::column_distinct_counts(*ctx->get_connection().context, schema, tname,
                                 want, ndv);
  std::lock_guard<std::mutex> guard(share->ndv_mutex);
  share->ndv= std::move(ndv);
}

void ha_duckdb::set_rec_per_key()
{
  ulonglong rows= share->est_rows.load();
  if (!rows)
    return;
  std::lock_guard<std::mutex> guard(share->ndv_mutex);
  if (share->ndv.size() != table->s->fields)
    return;
  for (uint k= 0; k < table->s->keys; k++)
  {
    KEY *key= table->key_info + k;
    double groups= 1;
    for (uint j= 0; j < key->user_defined_key_parts; j++)
    {
      ulonglong d= share->ndv[key->key_part[j].fieldnr - 1];
      if (!d)
        break;
      groups= MY_MIN(groups * (double) d, (double) rows);
      ulong rpk= (ulong) MY_MAX(1.0, (double) rows / groups);
      if ((key->flags & HA_NOSAME) && j + 1 == key->user_defined_key_parts)
        rpk= 1;
      key->rec_per_key[j]= rpk;
    }
  }
}

int ha_duckdb::info(uint flag)
{
  DBUG_ENTER("ha_duckdb::info");
  if (flag & HA_STATUS_ERRKEY)
    errkey= m_dup_key;
  if ((flag & HA_STATUS_VARIABLE) && share && table)
    refresh_row_estimate();
  if (flag & HA_STATUS_VARIABLE)
  {
    /* Retrieve variable info, such as row counts and file lengths */
    stats.records= records();
    if (share && table)
    {
      stats.records= MY_MAX(stats.records, (ha_rows) share->est_rows.load());
      set_rec_per_key();
    }
    stats.deleted= 0;
    // stats.data_file_length =
    // stats.index_file_length =
    // stats.delete_length =
    stats.check_time= 0;
    // stats.mrr_length_per_rec =

    // stats.data_file_length may be unset for TIAMAT; avoid division by
    // garbage.
    if (stats.records == 0 || stats.data_file_length == 0)
      stats.mean_rec_length= 0;
    else
      stats.mean_rec_length= (ulong) (stats.data_file_length / stats.records);
  }

  DBUG_RETURN(0);
}

ha_rows ha_duckdb::records()
{
  DBUG_ENTER("ha_tiamat::records");
  // Optimizer may call records()/info() in contexts where ha_share isn't
  // initialized for this handler instance. Return a conservative estimate.
  if (stats.records)
    DBUG_RETURN(stats.records);
  DBUG_RETURN(10);
}

int ha_duckdb::extra(enum ha_extra_function operation)
{
  DBUG_ENTER("ha_duckdb::extra");
  THD *thd= ha_thd();
  auto *ctx= get_duckdb_context(thd);

  switch (operation)
  {
  case HA_EXTRA_BEGIN_COPY:
    ctx->set_in_copy_ddl(true);
    break;
  case HA_EXTRA_END_COPY:
  case HA_EXTRA_ABORT_COPY:
    ctx->set_in_copy_ddl(false);
    break;
  case HA_EXTRA_IGNORE_DUP_KEY:
    m_extra_ignore= true;
    break;
  case HA_EXTRA_NO_IGNORE_DUP_KEY:
    m_extra_ignore= false;
    m_extra_update= false;
    break;
  case HA_EXTRA_WRITE_CAN_REPLACE:
    m_extra_replace= true;
    break;
  case HA_EXTRA_WRITE_CANNOT_REPLACE:
    m_extra_replace= false;
    break;
  case HA_EXTRA_INSERT_WITH_UPDATE:
    m_extra_update= true;
    break;
  default:
    break;
  }
  DBUG_RETURN(0);
}

int ha_duckdb::delete_all_rows()
{
  DBUG_ENTER("ha_duckdb::delete_all_rows");
  int ret= 0;
  THD *thd= ha_thd();

  ret= duckdb_register_trx(thd);
  if (!ret)
    ret= duckdb_group_barrier(thd, false);
  if (ret)
    DBUG_RETURN(ret);

  auto *ctx= get_duckdb_context(thd);

  /* Discard any pending batch rows for this table */
  DatabaseTableNames dt(table->s->normalized_path.str);
  ctx->delete_appender(dt.db_name, dt.table_name);

  /* Execute DELETE FROM "schema"."table" */
  std::string query= "DELETE FROM " + quote_duckdb_identifier(dt.db_name) +
                     "." + quote_duckdb_identifier(dt.table_name);

  auto query_result= myduck::duckdb_query(ctx->get_connection(), query);
  if (query_result->HasError())
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_DML_ERROR, query_result->GetError().c_str(), "DuckDB");
    DBUG_RETURN(HA_DUCKDB_DML_ERROR);
  }

  DBUG_RETURN(0);
}

const COND *ha_duckdb::cond_push(const COND *)
{
  DBUG_ENTER("ha_duckdb::cond_push");
  DBUG_RETURN(NULL);
}

bool ha_duckdb::key_point_dml(bool update)
{
  THD *thd= ha_thd();
  if (!pushed_cond ||
      table->s->primary_key == MAX_KEY || table->s->virtual_fields ||
      myduck::thd_is_row_injection(thd) ||
      !myduck::key_has_index(table, table->s->primary_key))
    return false;
  KEY *pk= table->key_info + table->s->primary_key;
  if (!myduck::cond_fixes_key(pushed_cond, pk))
    return false;
  for (uint k= 0; update && k < table->s->keys; k++)
  {
    KEY *key= table->key_info + k;
    if (k != table->s->primary_key && !(key->flags & HA_NOSAME))
      continue;
    for (uint j= 0; j < key->user_defined_key_parts; j++)
      if (bitmap_is_set(table->write_set, key->key_part[j].fieldnr - 1))
        return false;
  }
  std::string schema(table->s->db.str, table->s->db.length);
  std::string tname(table->s->table_name.str, table->s->table_name.length);
  auto *ctx= get_duckdb_context(thd);
  if (ctx->table_pending(schema, tname))
    return false;
  std::vector<uint> key_cols;
  for (uint j= 0; j < pk->user_defined_key_parts; j++)
    key_cols.push_back(pk->key_part[j].fieldnr - 1);
  return myduck::key_rows_ready(*ctx->get_connection().context, schema, tname,
                                art_index_name(tname, pk, true), key_cols);
}

int ha_duckdb::direct_delete_rows_init()
{
  DBUG_ENTER("ha_duckdb::direct_delete_rows_init");
  if (myduck::thd_dml_has_order_or_limit(ha_thd()) ||
      myduck::thd_has_narrow_decimal_math(ha_thd()) || key_point_dml(false))
    DBUG_RETURN(HA_ERR_WRONG_COMMAND);
  DBUG_RETURN(0);
}

int ha_duckdb::direct_delete_rows(ha_rows *delete_rows)
{
  DBUG_ENTER("ha_duckdb::direct_delete_rows");
  int ret= 0;
  THD *thd= ha_thd();
  LEX_STRING *source_query= thd_query_string(thd);
  if (myduck::mariadb_query_has_lexical_mismatch(
          thd, source_query->str, source_query->length))
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_DML_ERROR,
             "Unsafe MariaDB lexical mismatch in forwarded SQL",
             "DuckDB");
    DBUG_RETURN(HA_DUCKDB_DML_ERROR);
  }

  ret= duckdb_register_trx(thd);
  if (!ret)
    ret= duckdb_group_barrier(thd, false);
  if (ret)
    DBUG_RETURN(ret);

  auto *ctx= get_duckdb_context(thd);

  /* Flush any pending batch rows so DuckDB sees consistent data */
  std::string error_msg;
  if (ctx->flush_appenders(error_msg))
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_APPEND_ERROR, error_msg.c_str(), "DuckDB");
    DBUG_RETURN(HA_DUCKDB_DML_ERROR);
  }

  /* Execute the original DELETE statement in DuckDB */
  std::string query;
  if (myduck::forwarded_query(thd, query))
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_DML_ERROR,
             "Unsupported prepared statement parameter", "DuckDB");
    DBUG_RETURN(HA_DUCKDB_DML_ERROR);
  }
  auto result= myduck::duckdb_query(thd, query, true);
  if (result->HasError())
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_DML_ERROR, result->GetError().c_str(), "DuckDB");
    DBUG_RETURN(HA_DUCKDB_DML_ERROR);
  }

  /* DuckDB returns a single row with the count of affected rows */
  auto chunk= result->Fetch();
  if (chunk && chunk->size() > 0)
    *delete_rows= chunk->GetValue(0, 0).GetValue<int64_t>();
  else
    *delete_rows= 0;

  srv_duckdb_status.duckdb_rows_delete+= *delete_rows;

  DBUG_RETURN(0);
}

int ha_duckdb::direct_update_rows_init(List<Item> *update_fields
                                       __attribute__((unused)))
{
  DBUG_ENTER("ha_duckdb::direct_update_rows_init");
  if (myduck::thd_dml_has_order_or_limit(ha_thd()) ||
      myduck::thd_has_narrow_decimal_math(ha_thd()))
    DBUG_RETURN(HA_ERR_WRONG_COMMAND);
  for (uint k= 0; k < table->s->keys; k++)
  {
    const KEY *key= table->key_info + k;
    if (!(key->flags & HA_NOSAME))
      continue;
    for (uint i= 0; i < key->user_defined_key_parts; i++)
      if (bitmap_is_set(table->write_set,
                        key->key_part[i].field->field_index))
        DBUG_RETURN(HA_ERR_WRONG_COMMAND);
  }
  if (key_point_dml(true))
    DBUG_RETURN(HA_ERR_WRONG_COMMAND);
  DBUG_RETURN(0);
}

int ha_duckdb::direct_update_rows(ha_rows *update_rows, ha_rows *found_rows)
{
  DBUG_ENTER("ha_duckdb::direct_update_rows");
  int ret= 0;
  THD *thd= ha_thd();
  LEX_STRING *source_query= thd_query_string(thd);
  if (myduck::mariadb_query_has_lexical_mismatch(
          thd, source_query->str, source_query->length))
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_DML_ERROR,
             "Unsafe MariaDB lexical mismatch in forwarded SQL",
             "DuckDB");
    DBUG_RETURN(HA_DUCKDB_DML_ERROR);
  }

  ret= duckdb_register_trx(thd);
  if (!ret)
    ret= duckdb_group_barrier(thd, false);
  if (ret)
    DBUG_RETURN(ret);

  auto *ctx= get_duckdb_context(thd);

  /* Flush any pending batch rows so DuckDB sees consistent data */
  std::string error_msg;
  if (ctx->flush_appenders(error_msg))
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_APPEND_ERROR, error_msg.c_str(), "DuckDB");
    DBUG_RETURN(HA_DUCKDB_DML_ERROR);
  }

  /* Execute the original UPDATE statement in DuckDB */
  std::string query;
  if (myduck::forwarded_query(thd, query))
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_DML_ERROR,
             "Unsupported prepared statement parameter", "DuckDB");
    DBUG_RETURN(HA_DUCKDB_DML_ERROR);
  }
  auto result= myduck::duckdb_query(thd, query, true);
  if (result->HasError())
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_DML_ERROR, result->GetError().c_str(), "DuckDB");
    DBUG_RETURN(HA_DUCKDB_DML_ERROR);
  }

  /* DuckDB returns a single row with the count of affected rows */
  auto chunk= result->Fetch();
  ha_rows affected= 0;
  if (chunk && chunk->size() > 0)
    affected= chunk->GetValue(0, 0).GetValue<int64_t>();

  *update_rows= affected;
  *found_rows= affected;

  srv_duckdb_status.duckdb_rows_update+= affected;

  DBUG_RETURN(0);
}

static int duckdb_begin_stmt(THD *thd, bool write)
{
  int ret= duckdb_register_trx(thd);
  if (ret)
    return ret;
  if (write && thd_test_options(thd, OPTION_NOT_AUTOCOMMIT | OPTION_BEGIN) &&
      !myduck::thd_is_replication_applier(thd))
    get_duckdb_context(thd)->stmt_begin();
  return 0;
}

int ha_duckdb::external_lock(THD *thd, int lock_type)
{
  DBUG_ENTER("ha_duckdb::external_lock");
  if (lock_type != F_UNLCK)
  {
    /* DuckDB has no row locks: reject SELECT ... FOR UPDATE / LOCK IN SHARE MODE. */
    if (thd_sql_command(thd) == SQLCOM_SELECT &&
        (table->reginfo.lock_type == TL_READ_WITH_SHARED_LOCKS ||
         table->reginfo.lock_type >= TL_FIRST_WRITE))
    {
      my_error(ER_NOT_SUPPORTED_YET, MYF(0), "locking SELECT");
      DBUG_RETURN(HA_ERR_WRONG_COMMAND);
    }

    /* DuckDB does not support XA transactions. Reject DML early. */
    if (myduck::reject_xa_if_active(thd))
      DBUG_RETURN(HA_ERR_WRONG_COMMAND);

    int ret= duckdb_begin_stmt(thd, lock_type != F_RDLCK);
    if (ret)
      DBUG_RETURN(ret);
  }
  DBUG_RETURN(0);
}

int ha_duckdb::start_stmt(THD *thd, thr_lock_type lock_type)
{
  DBUG_ENTER("ha_duckdb::start_stmt");
  if (myduck::reject_xa_if_active(thd))
    DBUG_RETURN(HA_ERR_WRONG_COMMAND);
  DBUG_RETURN(duckdb_begin_stmt(thd, lock_type >= TL_FIRST_WRITE));
}

uint ha_duckdb::lock_count(void) const { return 0; }

THR_LOCK_DATA **ha_duckdb::store_lock(THD *, THR_LOCK_DATA **to,
                                      enum thr_lock_type)
{
  return to;
}

ha_rows ha_duckdb::records_in_range(uint inx, const key_range *min_key,
                                    const key_range *max_key, page_range *)
{
  DBUG_ENTER("ha_duckdb::records_in_range");
  ulonglong rows= share ? share->est_rows.load() : 0;
  KEY *key= table->key_info + inx;
  if (!rows || !key->rec_per_key)
    DBUG_RETURN(10);
  uint eq= 0;
  uint off= 0;
  bool bounded= false;
  for (uint j= 0; j < key->user_defined_key_parts; j++)
  {
    uint len= key->key_part[j].store_length;
    bool lo= min_key && off + len <= min_key->length;
    bool hi= max_key && off + len <= max_key->length;
    if (lo && hi && !memcmp(min_key->key + off, max_key->key + off, len))
    {
      eq++;
      off+= len;
      continue;
    }
    bounded= lo || hi;
    break;
  }
  if (eq && !key->rec_per_key[eq - 1])
    DBUG_RETURN(10);
  double est= eq ? (double) key->rec_per_key[eq - 1] : (double) rows;
  if (eq == key->user_defined_key_parts && (key->flags & HA_NOSAME))
    est= 1;
  if (bounded)
    est/= 3;
  DBUG_RETURN((ha_rows) MY_MAX(1.0, est));
}

/* ----- DDL operations ----- */


struct Mdb_index
{
  std::string name;
  std::vector<std::string> cols;
  bool primary;
};

static std::vector<Mdb_index> mdb_indexes(TABLE *t, const std::string &table)
{
  std::vector<Mdb_index> out;
  if (!t || t->s->primary_key == MAX_KEY)
    return out;
  for (uint k= 0; k < t->s->keys; k++)
  {
    bool primary= k == t->s->primary_key;
    if (!art_key_eligible(t->key_info + k, primary))
      continue;
    Mdb_index idx;
    idx.primary= primary;
    idx.name= art_index_name(table, t->key_info + k, primary);
    KEY *key= t->key_info + k;
    for (uint j= 0; j < key->user_defined_key_parts; j++)
    {
      Field *f= key->key_part[j].field;
      idx.cols.emplace_back(f->field_name.str, f->field_name.length);
    }
    out.push_back(std::move(idx));
  }
  return out;
}

static bool mdb_index_same(const Mdb_index &a, const Mdb_index &b)
{
  if (!duckdb::StringUtil::CIEquals(a.name, b.name) ||
      a.cols.size() != b.cols.size())
    return false;
  for (size_t i= 0; i < a.cols.size(); i++)
    if (!duckdb::StringUtil::CIEquals(a.cols[i], b.cols[i]))
      return false;
  return true;
}

static bool mdb_index_in(const Mdb_index &a, const std::vector<Mdb_index> &v)
{
  for (auto &b : v)
    if (mdb_index_same(a, b))
      return true;
  return false;
}

static std::string mdb_index_drop_sql(const std::string &schema,
                                      const std::string &name)
{
  return "DROP INDEX IF EXISTS " + quote_duckdb_identifier(schema) + "." +
         quote_duckdb_identifier(name);
}

static std::string mdb_index_create_sql(const std::string &schema,
                                        const std::string &table,
                                        const Mdb_index &idx)
{
  std::string cols;
  for (auto &c : idx.cols)
    cols+= (cols.empty() ? "" : ", ") + quote_duckdb_identifier(c);
  return "CREATE INDEX " + quote_duckdb_identifier(idx.name) + " ON " +
         quote_duckdb_identifier(schema) + "." +
         quote_duckdb_identifier(table) + " (" + cols + ")";
}

static bool mdb_unquote(std::string &s, char q)
{
  if (s.size() < 2 || s.front() != q || s.back() != q)
    return true;
  std::string out;
  for (size_t i= 1; i + 1 < s.size(); i++)
  {
    out+= s[i];
    if (s[i] == q)
    {
      if (i + 2 >= s.size() || s[i + 1] != q)
        return false;
      i++;
    }
  }
  s= out;
  return true;
}

static bool mdb_index_columns(const std::string &list,
                              std::vector<std::string> &cols)
{
  if (list.size() < 3 || list.front() != '[' || list.back() != ']')
    return false;
  std::vector<std::string> items(1);
  char quote= 0;
  for (size_t i= 1; i + 1 < list.size(); i++)
  {
    char c= list[i];
    if (quote)
    {
      if (c == quote && i + 2 < list.size() && list[i + 1] == quote)
      {
        items.back()+= c;
        i++;
      }
      else if (c == quote)
        quote= 0;
      items.back()+= c;
    }
    else if (c == '\'' || c == '"')
    {
      quote= c;
      items.back()+= c;
    }
    else if (c == ',' && i + 2 < list.size() && list[i + 1] == ' ')
    {
      items.emplace_back();
      i++;
    }
    else
      items.back()+= c;
  }
  if (quote)
    return false;
  for (auto &item : items)
  {
    if (!mdb_unquote(item, '\'') || !mdb_unquote(item, '"') || item.empty())
      return false;
    cols.push_back(item);
  }
  return true;
}

static int mdb_existing_indexes(duckdb::Connection &con,
                                const std::string &schema,
                                const std::string &table,
                                std::vector<Mdb_index> &out)
{
  std::string prefix= table + "__mdb_";
  auto r= myduck::duckdb_query(
      con, "SELECT index_name, expressions FROM duckdb_indexes() WHERE "
           "schema_name = " +
               duckdb::KeywordHelper::WriteQuoted(schema, '\'') +
               " AND table_name = " +
               duckdb::KeywordHelper::WriteQuoted(table, '\''));
  if (r->HasError())
    return -1;
  auto &res= r->Collection();
  for (duckdb::idx_t i= 0; i < res.Count(); i++)
  {
    std::string name= res.GetValue(0, i).ToString();
    if (name.size() <= prefix.size() ||
        !duckdb::StringUtil::CIEquals(name.substr(0, prefix.size()), prefix))
      continue;
    Mdb_index idx;
    idx.name= name;
    idx.primary=
        duckdb::StringUtil::CIEquals(name.substr(prefix.size()), "pk");
    auto v= res.GetValue(1, i);
    if (v.IsNull() || !mdb_index_columns(v.ToString(), idx.cols))
      idx.cols.clear();
    out.push_back(std::move(idx));
  }
  return 0;
}

int ha_duckdb::create(const char *name, TABLE *form,
                      HA_CREATE_INFO *create_info)
{
  DBUG_ENTER("ha_duckdb::create");
  THD *thd= ha_thd();

  int ret= duckdb_register_trx(thd);
  if (!ret)
    ret= duckdb_group_barrier(thd, true);
  if (ret)
    DBUG_RETURN(ret);

  DatabaseTableNames dt(name);
  CreateTableConvertor convertor(thd, form, create_info, dt.db_name,
                                 dt.table_name);

  if (convertor.check())
    DBUG_RETURN(HA_DUCKDB_CREATE_ERROR);

  std::string query= convertor.translate();

  auto *ctx= get_duckdb_context(thd);
  auto query_result= myduck::duckdb_query(ctx->get_connection(), query);

  if (query_result->HasError())
  {
    push_duckdb_query_error(query_result->GetError());
    DBUG_RETURN(HA_DUCKDB_CREATE_ERROR);
  }

  for (auto &idx : mdb_indexes(form, dt.table_name))
  {
    query_result= myduck::duckdb_query(
        ctx->get_connection(),
        mdb_index_create_sql(dt.db_name, dt.table_name, idx));
    if (query_result->HasError())
    {
      push_duckdb_query_error(query_result->GetError());
      DBUG_RETURN(HA_DUCKDB_CREATE_ERROR);
    }
  }

  DBUG_RETURN(0);
}

int ha_duckdb::delete_table(const char *name)
{
  DBUG_ENTER("ha_duckdb::delete_table");
  THD *thd= ha_thd();

  int ret= duckdb_register_trx(thd);
  if (!ret)
    ret= duckdb_group_barrier(thd, true);
  if (ret)
    DBUG_RETURN(ret);

  DatabaseTableNames dt(name);

  std::string query= "DROP TABLE IF EXISTS " +
                     quote_duckdb_identifier(dt.db_name) + "." +
                     quote_duckdb_identifier(dt.table_name);

  auto *ctx= get_duckdb_context(thd);
  bool tmp_table= dt.table_name.compare(0, 4, "#sql") == 0;
  if (tmp_table)
    ctx->delete_appender(dt.db_name, dt.table_name);
  auto query_result= myduck::duckdb_query(ctx->get_connection(), query);
  if (tmp_table && query_result->HasError() && ctx->has_transaction())
  {
    std::string error_msg;
    ctx->duckdb_trans_rollback(error_msg);
    query_result= myduck::duckdb_query(ctx->get_connection(), query);
  }

  if (query_result == nullptr || query_result->HasError())
    DBUG_RETURN(HA_DUCKDB_DROP_TABLE_ERROR);

  /*
    Drop the AUTO_INCREMENT sequence, if any. It must go after the table:
    while the column default exists the catalog dependency blocks the drop.
    The name is derived from the table alone, so no lookup is needed and
    the statement is harmless for tables without AUTO_INCREMENT.
  */
  std::string seq_query= "DROP SEQUENCE IF EXISTS " +
                         quote_duckdb_identifier(dt.db_name) + "." +
                         quote_duckdb_identifier(
                             autoinc_sequence_name(dt.table_name));
  auto seq_result= myduck::duckdb_query(ctx->get_connection(), seq_query);

  if (seq_result == nullptr || seq_result->HasError())
    DBUG_RETURN(HA_DUCKDB_DROP_TABLE_ERROR);

  if (tmp_table && ctx->has_transaction())
  {
    std::string error_msg;
    if (ctx->duckdb_trans_commit(error_msg))
    {
      ctx->duckdb_trans_rollback(error_msg);
      DBUG_RETURN(HA_DUCKDB_DROP_TABLE_ERROR);
    }
  }

  key_filters_forget(name, false);
  DBUG_RETURN(0);
}

int ha_duckdb::rename_table(const char *from, const char *to)
{
  DBUG_ENTER("ha_duckdb::rename_table");
  THD *thd= ha_thd();

  int ret= duckdb_register_trx(thd);
  if (!ret)
    ret= duckdb_group_barrier(thd, true);
  if (ret)
    DBUG_RETURN(ret);

  DatabaseTableNames old_t(from);
  DatabaseTableNames new_t(to);

  auto convertor= std::make_unique<RenameTableConvertor>(
      old_t.db_name, old_t.table_name, new_t.db_name, new_t.table_name);

  if (convertor->check())
    DBUG_RETURN(HA_DUCKDB_RENAME_ERROR);

  std::string query= convertor->translate();

  auto *ctx= get_duckdb_context(thd);
  std::string error_msg;
  ret= ctx->flush_appenders(error_msg);
  if (ret)
    DBUG_RETURN(ret);

  std::vector<Mdb_index> indexes;
  if (mdb_existing_indexes(ctx->get_connection(), old_t.db_name,
                           old_t.table_name, indexes))
    DBUG_RETURN(HA_DUCKDB_RENAME_ERROR);
  for (auto &idx : indexes)
  {
    auto drop_result= myduck::duckdb_query(
        ctx->get_connection(), mdb_index_drop_sql(old_t.db_name, idx.name));
    if (drop_result->HasError())
      DBUG_RETURN(HA_DUCKDB_RENAME_ERROR);
  }

  auto query_result= myduck::duckdb_query(ctx->get_connection(), query);

  if (query_result->HasError())
    DBUG_RETURN(HA_DUCKDB_RENAME_ERROR);

  key_filters_forget(from, false);
  key_filters_forget(to, false);
  for (auto &idx : indexes)
  {
    if (idx.cols.empty())
      continue;
    idx.name= new_t.table_name + idx.name.substr(old_t.table_name.size());
    query_result= myduck::duckdb_query(
        ctx->get_connection(),
        mdb_index_create_sql(new_t.db_name, new_t.table_name, idx));
    if (query_result->HasError())
      DBUG_RETURN(HA_DUCKDB_RENAME_ERROR);
  }
  DBUG_RETURN(0);
}

int ha_duckdb::truncate()
{
  DBUG_ENTER("ha_duckdb::truncate");
  THD *thd= ha_thd();

  int ret= duckdb_register_trx(thd);
  if (!ret)
    ret= duckdb_group_barrier(thd, true);
  if (ret)
    DBUG_RETURN(ret);

  std::string schema_name(table->s->db.str, table->s->db.length);
  std::string table_name(table->s->table_name.str,
                         table->s->table_name.length);

  std::ostringstream query;
  query << "USE " << quote_duckdb_identifier(schema_name) << ";";
  query << "TRUNCATE TABLE " << quote_duckdb_identifier(table_name) << ";";

  auto *ctx= get_duckdb_context(thd);
  auto query_result= myduck::duckdb_query(ctx->get_connection(), query.str());

  if (query_result->HasError())
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_TRUNCATE_TABLE_ERROR, query_result->GetError().c_str(), "DuckDB");
    DBUG_RETURN(HA_DUCKDB_TRUNCATE_TABLE_ERROR);
  }

  key_filters_forget(table->s->normalized_path.str, true);
  DBUG_RETURN(0);
}

/* ----- ALTER TABLE (inplace) ----- */

static inline bool database_changed(const char *old_schema,
                                    const char *new_schema)
{
  return strcasecmp(old_schema, new_schema) != 0;
}

static bool unique_key_column_changed(TABLE *old_table, TABLE *new_table)
{
  for (uint k= 0; k < new_table->s->keys; k++)
  {
    const KEY *key= new_table->key_info + k;
    if (!(key->flags & HA_NOSAME))
      continue;
    for (uint i= 0; i < key->user_defined_key_parts; i++)
    {
      Field *nf= key->key_part[i].field;
      Field *of= nullptr;
      for (Field **f= old_table->field; *f; f++)
        if (!strcasecmp((*f)->field_name.str,
                           nf->field_name.str))
        {
          of= *f;
          break;
        }
      if (!of || of->real_type() != nf->real_type() ||
          of->field_length != nf->field_length ||
          of->charset() != nf->charset() ||
          of->is_unsigned() != nf->is_unsigned())
        return true;
    }
  }
  return false;
}

enum_alter_inplace_result
ha_duckdb::check_if_supported_inplace_alter(TABLE *altered_table,
                                            Alter_inplace_info *ha_alter_info)
{
  DBUG_ENTER("ha_duckdb::check_if_supported_inplace_alter");

  if (database_changed(table->s->db.str, altered_table->s->db.str))
    DBUG_RETURN(HA_ALTER_INPLACE_NOT_SUPPORTED);

  if (ha_alter_info->alter_info->flags & ALTER_COLUMN_ORDER)
    DBUG_RETURN(HA_ALTER_INPLACE_NOT_SUPPORTED);

  if (ha_alter_info->error_if_not_empty)
    DBUG_RETURN(HA_ALTER_INPLACE_NOT_SUPPORTED);

  if (ha_alter_info->handler_flags &
      (ALTER_ADD_UNIQUE_INDEX | ALTER_ADD_PK_INDEX))
    DBUG_RETURN(HA_ALTER_INPLACE_NOT_SUPPORTED);

  if ((ha_alter_info->handler_flags & ALTER_STORED_COLUMN_TYPE) &&
      unique_key_column_changed(table, altered_table))
    DBUG_RETURN(HA_ALTER_INPLACE_NOT_SUPPORTED);

  if ((ha_alter_info->alter_info->flags & ALTER_RENAME) &&
      (!mdb_indexes(table, "").empty() ||
       !mdb_indexes(altered_table, "").empty()))
    DBUG_RETURN(HA_ALTER_INPLACE_NOT_SUPPORTED);

  /* Reject ALTER on tables without PK when require_primary_key is ON */
  if (myduck::require_primary_key && table->s->primary_key == MAX_KEY)
  {
    my_error(ER_REQUIRES_PRIMARY_KEY, MYF(0));
    DBUG_RETURN(HA_ALTER_ERROR);
  }

  DBUG_RETURN(HA_ALTER_INPLACE_NO_LOCK);
}

bool ha_duckdb::commit_inplace_alter_table(TABLE *altered_table,
                                           Alter_inplace_info *ha_alter_info,
                                           bool commit)
{
  DBUG_ENTER("ha_duckdb::commit_inplace_alter_table");

  if (!commit)
    DBUG_RETURN(false);

  THD *thd= ha_thd();
  int ret= duckdb_register_trx(thd);
  if (!ret)
    ret= duckdb_group_barrier(thd, true);
  if (ret)
    DBUG_RETURN(true);

  ulonglong handler_flags= ha_alter_info->handler_flags;
  ulonglong sql_flags= ha_alter_info->alter_info->flags;

  using DDL_convertor= std::unique_ptr<AlterTableConvertor>;
  using DDL_convertors= std::vector<DDL_convertor>;
  DDL_convertor convertor;
  DDL_convertors convertors;

  std::string schema_name(table->s->db.str, table->s->db.length);
  std::string table_name(table->s->table_name.str,
                         table->s->table_name.length);

  if (handler_flags & ALTER_ADD_COLUMN)
  {
    convertor= std::make_unique<AddColumnConvertor>(
        schema_name, table_name, altered_table, ha_alter_info->alter_info);
    convertors.push_back(std::move(convertor));
  }

  if (handler_flags & ALTER_DROP_COLUMN)
  {
    convertor= std::make_unique<DropColumnConvertor>(
        schema_name, table_name, table, altered_table,
        ha_alter_info->alter_info);
    convertors.push_back(std::move(convertor));
  }

  if ((sql_flags & ALTER_CHANGE_COLUMN) || (handler_flags & ALTER_COLUMN_NAME))
  {
    convertor= std::make_unique<ChangeColumnConvertor>(
        schema_name, table_name, altered_table, ha_alter_info->alter_info);
    convertors.push_back(std::move(convertor));
  }

  if (sql_flags & ALTER_CHANGE_COLUMN_DEFAULT)
  {
    convertor= std::make_unique<ChangeColumnDefaultConvertor>(
        schema_name, table_name, table, altered_table);
    convertors.push_back(std::move(convertor));
  }

  /*
    When adding a primary key, set NOT NULL on the corresponding columns
    in DuckDB (DuckDB doesn't have indexes, but needs the constraint).
  */
  if (sql_flags & ALTER_ADD_INDEX)
  {
    convertor= std::make_unique<ChangeColumnForPrimaryKeyConvertor>(
        schema_name, table_name, altered_table);
    convertors.push_back(std::move(convertor));
  }

  std::vector<std::string> statements;
  for (auto &conv : convertors)
  {
    if (!conv || conv->check())
      DBUG_RETURN(true);

    std::string sql= conv->translate();
    if (!sql.empty())
      statements.push_back(std::move(sql));
  }

  /* A single MariaDB ALTER TABLE can produce multiple DuckDB statements.
     Execute the generated operations atomically on a dedicated connection. */
  auto con= myduck::DuckdbManager::CreateConnection();
  std::vector<Mdb_index> old_indexes;
  if (mdb_existing_indexes(*con, schema_name, table_name, old_indexes))
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC,
             "cannot read the DuckDB indexes of the table", "DuckDB");
    DBUG_RETURN(true);
  }
  std::vector<Mdb_index> new_indexes=
      mdb_indexes(altered_table, table_name);
  std::vector<Mdb_index> drop_indexes, create_indexes;
  if (statements.empty())
  {
    for (auto &idx : old_indexes)
      if (!mdb_index_in(idx, new_indexes))
        drop_indexes.push_back(idx);
    for (auto &idx : new_indexes)
      if (!mdb_index_in(idx, old_indexes))
        create_indexes.push_back(idx);
    if (drop_indexes.empty() && create_indexes.empty())
      DBUG_RETURN(false);
  }
  else
  {
    drop_indexes= old_indexes;
    create_indexes= new_indexes;
  }

  auto run_in_transaction= [&](bool with_index, std::string &error) {
    std::vector<std::string> steps;
    if (with_index && !drop_indexes.empty())
      steps.push_back("DELETE FROM " + quote_duckdb_identifier(schema_name) +
                      "." + quote_duckdb_identifier(table_name) +
                      " WHERE false");
    if (with_index)
      for (auto &idx : drop_indexes)
        steps.push_back(mdb_index_drop_sql(schema_name, idx.name));
    steps.insert(steps.end(), statements.begin(), statements.end());
    if (with_index)
      for (auto &idx : create_indexes)
        steps.push_back(mdb_index_create_sql(schema_name, table_name, idx));
    if (steps.empty())
      return true;
    auto r= myduck::duckdb_query(*con, "BEGIN");
    if (r->HasError())
    {
      error= r->GetError();
      return false;
    }
    for (const auto &sql : steps)
    {
      r= myduck::duckdb_query(*con, sql);
      if (r->HasError())
      {
        error= r->GetError();
        myduck::duckdb_query(*con, "ROLLBACK");
        return false;
      }
    }
    r= myduck::duckdb_query(*con, "COMMIT");
    if (r->HasError())
    {
      error= r->GetError();
      if (con->HasActiveTransaction())
        myduck::duckdb_query(*con, "ROLLBACK");
      return false;
    }
    return true;
  };

  std::string error;
  if (run_in_transaction(true, error))
    DBUG_RETURN(false);
  if (drop_indexes.empty() ||
      error.find("index depends on") == std::string::npos)
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC, error.c_str(), "DuckDB");
    DBUG_RETURN(true);
  }

  auto index_warn= [](const std::string &msg) {
    sql_print_warning("DuckDB: key index: %s", msg.c_str());
  };
  for (auto &idx : drop_indexes)
  {
    auto r= myduck::duckdb_query(*con, mdb_index_drop_sql(schema_name, idx.name));
    if (r->HasError())
    {
      my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC, r->GetError().c_str(),
               "DuckDB");
      DBUG_RETURN(true);
    }
  }
  error.clear();
  if (!run_in_transaction(false, error))
  {
    for (auto &idx : drop_indexes)
    {
      if (idx.cols.empty())
        continue;
      auto r= myduck::duckdb_query(
          *con, mdb_index_create_sql(schema_name, table_name, idx));
      if (r->HasError())
        index_warn(r->GetError());
    }
    my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC, error.c_str(), "DuckDB");
    DBUG_RETURN(true);
  }
  for (auto &idx : create_indexes)
  {
    auto r= myduck::duckdb_query(
        *con, mdb_index_create_sql(schema_name, table_name, idx));
    if (r->HasError())
      index_warn(r->GetError());
  }

  DBUG_RETURN(false);
}

/* ----- Plugin declaration ----- */

my_bool allow_run_in_duckdb= FALSE;

/* ---- global variables (no DuckDB push) ---- */

static MYSQL_SYSVAR_BOOL(allow_run_in_duckdb, allow_run_in_duckdb,
                         PLUGIN_VAR_RQCMDARG,
                         "Allow execution of run_in_duckdb() function "
                         "(requires SUPER privilege)",
                         NULL, NULL, FALSE);

my_bool allow_duckdb_file_io= FALSE;
char *duckdb_remote_url_prefixes= NULL;

static MYSQL_SYSVAR_BOOL(allow_file_io, allow_duckdb_file_io,
                         PLUGIN_VAR_RQCMDARG,
                         "Allow the duckdb_load_*, duckdb_export_* and "
                         "duckdb_export_database() functions to access "
                         "files (also requires the FILE privilege)",
                         NULL, NULL, FALSE);

static MYSQL_SYSVAR_STR(remote_url_prefixes, duckdb_remote_url_prefixes,
                        PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_MEMALLOC,
                        "Comma-separated list of https://, http:// or s3:// "
                        "URL prefixes the duckdb_load_* functions may read "
                        "from. Empty (the default) disables remote reads",
                        NULL, NULL, "");

/* ---- Quack (MDEV-41383, see Quack.MD) ---- */

my_bool quack_enabled= FALSE;
static MYSQL_SYSVAR_BOOL(quack_enabled, quack_enabled,
                         PLUGIN_VAR_READONLY | PLUGIN_VAR_RQCMDARG,
                         "Serve DuckDB tables over the Quack protocol, with "
                         "MariaDB accounts and grants (TLS only)",
                         NULL, NULL, FALSE);
char *quack_bind_address= NULL;
static MYSQL_SYSVAR_STR(quack_bind_address, quack_bind_address,
                        PLUGIN_VAR_READONLY | PLUGIN_VAR_RQCMDARG,
                        "Comma-separated addresses the Quack listener binds "
                        "(one socket each)",
                        NULL, NULL, "127.0.0.1");
uint quack_port= 0;
static MYSQL_SYSVAR_UINT(quack_port, quack_port,
                         PLUGIN_VAR_READONLY | PLUGIN_VAR_RQCMDARG,
                         "Quack listener port (0: any free port, see "
                         "Duckdb_quack_endpoints)",
                         NULL, NULL, 0, 0, 65535, 0);
char *quack_ssl_cert= NULL;
static MYSQL_SYSVAR_STR(quack_ssl_cert, quack_ssl_cert,
                        PLUGIN_VAR_READONLY | PLUGIN_VAR_RQCMDARG,
                        "PEM certificate of the Quack listener (required)",
                        NULL, NULL, NULL);
char *quack_ssl_key= NULL;
static MYSQL_SYSVAR_STR(quack_ssl_key, quack_ssl_key,
                        PLUGIN_VAR_READONLY | PLUGIN_VAR_RQCMDARG,
                        "PEM private key of the Quack listener (required, "
                        "unencrypted)",
                        NULL, NULL, NULL);
uint quack_max_connections= 64;
static MYSQL_SYSVAR_UINT(quack_max_connections, quack_max_connections,
                         PLUGIN_VAR_READONLY | PLUGIN_VAR_RQCMDARG,
                         "Concurrent Quack client connections; more are "
                         "refused",
                         NULL, NULL, 64, 1, 65536, 0);
uint quack_max_sessions= 256;
static MYSQL_SYSVAR_UINT(quack_max_sessions, quack_max_sessions,
                         PLUGIN_VAR_READONLY | PLUGIN_VAR_RQCMDARG,
                         "Open Quack sessions; more logins are refused",
                         NULL, NULL, 256, 1, 1048576, 0);
uint quack_max_transaction_seconds= 300;
static MYSQL_SYSVAR_UINT(quack_max_transaction_seconds,
                         quack_max_transaction_seconds,
                         PLUGIN_VAR_READONLY | PLUGIN_VAR_RQCMDARG,
                         "A Quack session whose transaction stays open "
                         "longer is closed",
                         NULL, NULL, 300, 1, 604800, 0);
uint quack_max_heartbeat_seconds= 300;
static MYSQL_SYSVAR_UINT(quack_max_heartbeat_seconds,
                         quack_max_heartbeat_seconds,
                         PLUGIN_VAR_READONLY | PLUGIN_VAR_RQCMDARG,
                         "Longest heartbeat lease a Quack client may ask for",
                         NULL, NULL, 300, 1, 604800, 0);

my_bool quack_bridge_test= FALSE;
static MYSQL_SYSVAR_BOOL(quack_bridge_test, quack_bridge_test,
                         PLUGIN_VAR_READONLY | PLUGIN_VAR_RQCMDARG,
                         "Enable QUACK_BRIDGE_TEST(), which checks MariaDB "
                         "grants through the Quack bridge (for tests; "
                         "requires SUPER)",
                         NULL, NULL, FALSE);

ulong quack_acl_queue_size= 64;
static void update_quack_acl_queue_size(THD *, struct st_mysql_sys_var *,
                                        void *var, const void *save)
{
  *(ulong *) var= *(const ulong *) save;
  quack_bridge::acl_queue_size= *(const ulong *) save;
}
static MYSQL_SYSVAR_ULONG(quack_acl_queue_size, quack_acl_queue_size,
                          PLUGIN_VAR_RQCMDARG,
                          "Quack authorization requests that may wait for "
                          "the ACL worker; more are denied (0 denies all)",
                          NULL, update_quack_acl_queue_size, 64, 0, 65536, 0);

ulong quack_acl_timeout_ms= 5000;
static void update_quack_acl_timeout_ms(THD *, struct st_mysql_sys_var *,
                                        void *var, const void *save)
{
  *(ulong *) var= *(const ulong *) save;
  quack_bridge::acl_timeout_ms= *(const ulong *) save;
}
static MYSQL_SYSVAR_ULONG(quack_acl_timeout_ms, quack_acl_timeout_ms,
                          PLUGIN_VAR_RQCMDARG,
                          "How long a Quack authorization request may wait, "
                          "in milliseconds; longer ones are denied (0 denies "
                          "all)",
                          NULL, update_quack_acl_timeout_ms, 5000, 0,
                          3600000, 0);

static MYSQL_SYSVAR_BOOL(copy_ddl_in_batch, copy_ddl_in_batch,
                         PLUGIN_VAR_RQCMDARG,
                         "Use batch insert to speed up copy ddl", NULL, NULL,
                         TRUE);

static MYSQL_SYSVAR_BOOL(dml_in_batch, dml_in_batch, PLUGIN_VAR_RQCMDARG,
                         "Use batch to speed up INSERT/UPDATE/DELETE", NULL,
                         NULL, TRUE);

static MYSQL_SYSVAR_BOOL(update_modified_column_only,
                         update_modified_column_only, PLUGIN_VAR_RQCMDARG,
                         "Whether to only update modified columns", NULL, NULL,
                         TRUE);

static MYSQL_SYSVAR_ULONGLONG(autoinc_cache_size, autoinc_cache_size,
                              PLUGIN_VAR_RQCMDARG,
                              "Number of AUTO_INCREMENT ids reserved from the "
                              "backing DuckDB sequence per query",
                              NULL, NULL, 1000, 1, 1048576, 0);

/* ---- Global proxy variables (pushed into DuckDB) ---- */

static MYSQL_SYSVAR_ULONGLONG(memory_limit, myduck::global_memory_limit,
                              PLUGIN_VAR_RQCMDARG,
                              "DuckDB memory limit in bytes (0 = default)",
                              NULL, myduck::update_memory_limit_cb, 0, 0,
                              ULONGLONG_MAX, 0);

static MYSQL_SYSVAR_STR(temp_directory, myduck::global_duckdb_temp_directory,
                        PLUGIN_VAR_READONLY | PLUGIN_VAR_RQCMDARG,
                        "Directory for DuckDB temporary files", NULL, NULL,
                        NULL);

static MYSQL_SYSVAR_ULONGLONG(max_temp_directory_size,
                              myduck::global_max_temp_directory_size,
                              PLUGIN_VAR_RQCMDARG,
                              "Max disk space for DuckDB temp directory "
                              "(0 = 90%% of available)",
                              NULL, myduck::update_max_temp_directory_size_cb,
                              0, 0, ULONGLONG_MAX, 1024);

static MYSQL_SYSVAR_ULONGLONG(max_threads, myduck::global_max_threads,
                              PLUGIN_VAR_RQCMDARG,
                              "DuckDB max threads (0 = default)", NULL,
                              myduck::update_threads_cb, 0, 0, 1048576, 0);

static MYSQL_SYSVAR_ULONGLONG(async_threads, myduck::global_async_threads,
                              PLUGIN_VAR_RQCMDARG,
                              "DuckDB async I/O threads (0 = run I/O tasks "
                              "synchronously on the query threads)",
                              NULL, myduck::update_async_threads_cb, 0, 0,
                              1048576, 0);
static int check_apply_group_size(THD *, struct st_mysql_sys_var *, void *save,
                                  struct st_mysql_value *value)
{
  long long size;
  if (value->val_int(value, &size))
    return 1;
  if (size < 1 || size > 1000000)
  {
    my_printf_error(ER_UNKNOWN_ERROR,
                    "duckdb_apply_group_size must be between 1 and 1000000",
                    MYF(0));
    return 1;
  }
  *static_cast<ulonglong *>(save)= (ulonglong) size;
  return 0;
}

static MYSQL_SYSVAR_ULONGLONG(apply_group_size, apply_group_size,
                              PLUGIN_VAR_RQCMDARG,
                              "Replica: applier threads hand each transaction, "
                              "in commit order, to one writer thread that "
                              "commits up to this many in one DuckDB "
                              "transaction (1 = off)",
                              check_apply_group_size, NULL, 1, 1, 1000000, 0);

static MYSQL_SYSVAR_ULONGLONG(scan_page_rows, scan_page_rows,
                              PLUGIN_VAR_RQCMDARG,
                              "Rows read per DuckDB query by a full table "
                              "scan through the handler; 0 reads the whole "
                              "table in one query",
                              NULL, NULL, 524288, 0, ULONGLONG_MAX, 0);

static MYSQL_SYSVAR_ULONGLONG(apply_group_ms, apply_group_ms,
                              PLUGIN_VAR_RQCMDARG,
                              "Replica with duckdb_apply_group_size > 1: "
                              "maximum age in milliseconds of a group of "
                              "applied transactions before the writer "
                              "commits it",
                              NULL, NULL, 200, 0, 600000, 0);

static MYSQL_SYSVAR_BOOL(apply_track_position, apply_track_position,
                         PLUGIN_VAR_RQCMDARG,
                         "Serial replica: store the last applied GTID in "
                         "DuckDB table main.mdb_apply_pos in the same DuckDB "
                         "transaction as the applied rows. Transactions "
                         "committed by the group writer "
                         "(duckdb_apply_group_size > 1) do not update it",
                         NULL, NULL, FALSE);

static MYSQL_SYSVAR_BOOL(apply_key_locks, apply_key_locks,
                         PLUGIN_VAR_RQCMDARG,
                         "Parallel replica: lock primary keys of deleted and "
                         "updated rows at append time and report waits to the "
                         "parallel applier",
                         NULL, NULL, FALSE);

static MYSQL_SYSVAR_BOOL(two_phase_commit, two_phase_commit,
                         PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
                         "Register a prepare hook so DuckDB takes part in "
                         "two-phase commit (OFF: one-phase commit, no "
                         "transaction coordinator log sync). Read-only: "
                         "the server calls the hook of a transaction that "
                         "registered with it",
                         NULL, NULL, TRUE);

static MYSQL_SYSVAR_BOOL(disable_dict_fsst, myduck::global_disable_dict_fsst,
                         PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
                         "Do not use the DICT_FSST string compression for "
                         "newly written row groups: a row fetched by key "
                         "decodes one dictionary per string column",
                         NULL, NULL, FALSE);

static MYSQL_SYSVAR_STR(storage_compatibility,
                        myduck::global_storage_compatibility,
                        PLUGIN_VAR_READONLY | PLUGIN_VAR_RQCMDARG,
                        "DuckDB version whose on-disk format new databases "
                        "use (default v2.0.0; v1.0.0 writes strings as plain "
                        "FSST segments instead of DICT_FSST)",
                        NULL, NULL, NULL);

static MYSQL_SYSVAR_BOOL(use_direct_io, myduck::global_use_dio,
                         PLUGIN_VAR_READONLY | PLUGIN_VAR_RQCMDARG,
                         "Use Direct I/O for DuckDB data files", NULL, NULL,
                         FALSE);

static MYSQL_SYSVAR_BOOL(scheduler_process_partial,
                         myduck::global_scheduler_process_partial,
                         PLUGIN_VAR_RQCMDARG,
                         "Partially process tasks before rescheduling", NULL,
                         myduck::update_scheduler_process_partial_cb, FALSE);

static MYSQL_SYSVAR_ULONGLONG(checkpoint_threshold,
                              myduck::checkpoint_threshold,
                              PLUGIN_VAR_RQCMDARG,
                              "DuckDB WAL checkpoint threshold in bytes", NULL,
                              myduck::update_checkpoint_threshold_cb,
                              268435456, 0, ULONGLONG_MAX, 1024);

static MYSQL_SYSVAR_BOOL(use_double_for_decimal,
                         myduck::use_double_for_decimal, PLUGIN_VAR_RQCMDARG,
                         "Use DOUBLE for DECIMAL precision > 38", NULL, NULL,
                         TRUE);

static MYSQL_SYSVAR_BOOL(require_primary_key, myduck::require_primary_key,
                         PLUGIN_VAR_RQCMDARG,
                         "Require primary key for DuckDB tables", NULL, NULL,
                         TRUE);

static MYSQL_SYSVAR_ULONGLONG(appender_allocator_flush_threshold,
                              myduck::appender_allocator_flush_threshold,
                              PLUGIN_VAR_RQCMDARG,
                              "Flush appender allocator when batch memory "
                              "reaches this threshold",
                              NULL, myduck::update_appender_flush_threshold_cb,
                              67108864, 0, ULONGLONG_MAX, 1024);

static MYSQL_SYSVAR_SET(log_options, myduck::duckdb_log_options,
                        PLUGIN_VAR_RQCMDARG, "DuckDB operation types to log",
                        NULL, NULL, 0, &myduck::log_options_typelib);

/* ---- Session variables (propagated per-connection) ---- */

static MYSQL_THDVAR_ULONGLONG(merge_join_threshold, PLUGIN_VAR_RQCMDARG,
                              "Row count threshold to prefer merge join", NULL,
                              NULL, 4611686018427387904ULL, 0,
                              4611686018427387904ULL, 0);

static MYSQL_THDVAR_BOOL(force_no_collation, PLUGIN_VAR_RQCMDARG,
                         "Disable collation pushdown, use binary comparison",
                         NULL, NULL, FALSE);

static MYSQL_THDVAR_ENUM(explain_output, PLUGIN_VAR_RQCMDARG,
                         "DuckDB EXPLAIN output format", NULL, NULL,
                         myduck::EXPLAIN_PHYSICAL_ONLY,
                         &myduck::explain_output_typelib);

static MYSQL_THDVAR_SET(disabled_optimizers, PLUGIN_VAR_RQCMDARG,
                        "Disable specific DuckDB optimizer rules", NULL, NULL,
                        0, &myduck::disabled_optimizers_typelib);

static MYSQL_THDVAR_BOOL(cross_engine_ryow, PLUGIN_VAR_RQCMDARG,
                         "In cross-engine joins, read own uncommitted writes "
                         "from non-DuckDB tables via a direct handler scan in "
                         "the parent transaction (disables predicate pushdown "
                         "and index access path for those tables)",
                         NULL, NULL, FALSE);

/* ---- THDVAR accessor functions (used from duckdb_context.cc) ---- */

namespace myduck
{

ulonglong get_thd_merge_join_threshold(THD *thd)
{
  return THDVAR(thd, merge_join_threshold);
}

my_bool get_thd_force_no_collation(THD *thd)
{
  return THDVAR(thd, force_no_collation);
}

ulong get_thd_explain_output(THD *thd) { return THDVAR(thd, explain_output); }

ulonglong get_thd_disabled_optimizers(THD *thd)
{
  return THDVAR(thd, disabled_optimizers);
}

my_bool get_thd_cross_engine_ryow(THD *thd)
{
  return THDVAR(thd, cross_engine_ryow);
}

} // namespace myduck

static struct st_mysql_sys_var *duckdb_system_variables[]= {
    MYSQL_SYSVAR(allow_run_in_duckdb),
    MYSQL_SYSVAR(allow_file_io), MYSQL_SYSVAR(remote_url_prefixes),
    MYSQL_SYSVAR(quack_enabled), MYSQL_SYSVAR(quack_bind_address),
    MYSQL_SYSVAR(quack_port), MYSQL_SYSVAR(quack_ssl_cert),
    MYSQL_SYSVAR(quack_ssl_key), MYSQL_SYSVAR(quack_max_connections),
    MYSQL_SYSVAR(quack_max_sessions),
    MYSQL_SYSVAR(quack_max_transaction_seconds),
    MYSQL_SYSVAR(quack_max_heartbeat_seconds),
    MYSQL_SYSVAR(quack_bridge_test), MYSQL_SYSVAR(quack_acl_queue_size),
    MYSQL_SYSVAR(quack_acl_timeout_ms),
    MYSQL_SYSVAR(copy_ddl_in_batch), MYSQL_SYSVAR(dml_in_batch),
    MYSQL_SYSVAR(update_modified_column_only),
    MYSQL_SYSVAR(autoinc_cache_size),
    /* Global proxy */
    MYSQL_SYSVAR(memory_limit), MYSQL_SYSVAR(temp_directory),
    MYSQL_SYSVAR(max_temp_directory_size), MYSQL_SYSVAR(max_threads),
    MYSQL_SYSVAR(async_threads),
    MYSQL_SYSVAR(apply_group_size), MYSQL_SYSVAR(apply_group_ms),
    MYSQL_SYSVAR(scan_page_rows),
    MYSQL_SYSVAR(apply_track_position), MYSQL_SYSVAR(apply_key_locks),
    MYSQL_SYSVAR(two_phase_commit),
    MYSQL_SYSVAR(disable_dict_fsst), MYSQL_SYSVAR(storage_compatibility),
    MYSQL_SYSVAR(use_direct_io), MYSQL_SYSVAR(scheduler_process_partial),
    MYSQL_SYSVAR(checkpoint_threshold), MYSQL_SYSVAR(use_double_for_decimal),
    MYSQL_SYSVAR(require_primary_key),
    MYSQL_SYSVAR(appender_allocator_flush_threshold),
    MYSQL_SYSVAR(log_options),
    /* Session proxy */
    MYSQL_SYSVAR(merge_join_threshold), MYSQL_SYSVAR(force_no_collation),
    MYSQL_SYSVAR(explain_output), MYSQL_SYSVAR(disabled_optimizers),
    MYSQL_SYSVAR(cross_engine_ryow), NULL};

static int show_duckdb_version(MYSQL_THD, struct st_mysql_show_var *var,
                               void *, system_status_var *, enum_var_type)
{
  var->type= SHOW_CHAR;
  var->value= const_cast<char *>(duckdb::DuckDB::LibraryVersion());
  return 0;
}

static int show_wal_group_syncs(MYSQL_THD, struct st_mysql_show_var *var,
                                void *buff, system_status_var *, enum_var_type)
{
  *static_cast<longlong *>(buff)= (longlong) myduck::wal_group_syncs();
  var->type= SHOW_LONGLONG;
  var->value= static_cast<char *>(buff);
  return 0;
}

static int show_wal_group_commits(MYSQL_THD, struct st_mysql_show_var *var,
                                  void *buff, system_status_var *,
                                  enum_var_type)
{
  *static_cast<longlong *>(buff)= (longlong) myduck::wal_group_commits();
  var->type= SHOW_LONGLONG;
  var->value= static_cast<char *>(buff);
  return 0;
}

static struct st_mysql_show_var duckdb_status_variables[]= {
    {"Duckdb_version", (char *) show_duckdb_version, SHOW_SIMPLE_FUNC},
    {"Duckdb_quack", (char *) quack_status_variables, SHOW_ARRAY},
    {"Duckdb_rows_insert", (char *) &srv_duckdb_status.duckdb_rows_insert,
     SHOW_LONGLONG},
    {"Duckdb_rows_update", (char *) &srv_duckdb_status.duckdb_rows_update,
     SHOW_LONGLONG},
    {"Duckdb_rows_delete", (char *) &srv_duckdb_status.duckdb_rows_delete,
     SHOW_LONGLONG},
    {"Duckdb_rows_insert_in_batch",
     (char *) &srv_duckdb_status.duckdb_rows_insert_in_batch, SHOW_LONGLONG},
    {"Duckdb_rows_update_in_batch",
     (char *) &srv_duckdb_status.duckdb_rows_update_in_batch, SHOW_LONGLONG},
    {"Duckdb_rows_delete_in_batch",
     (char *) &srv_duckdb_status.duckdb_rows_delete_in_batch, SHOW_LONGLONG},
    {"Duckdb_rows_update_by_key",
     (char *) &srv_duckdb_status.duckdb_rows_update_by_key, SHOW_LONGLONG},
    {"Duckdb_rows_delete_by_key",
     (char *) &srv_duckdb_status.duckdb_rows_delete_by_key, SHOW_LONGLONG},
    {"Duckdb_commit", (char *) &srv_duckdb_status.duckdb_commit,
     SHOW_LONGLONG},
    {"Duckdb_rollback", (char *) &srv_duckdb_status.duckdb_rollback,
     SHOW_LONGLONG},
    {"Duckdb_index_lookups",
     (char *) &srv_duckdb_status.duckdb_index_lookups, SHOW_LONGLONG},
    {"Duckdb_select_pushdowns",
     (char *) &srv_duckdb_status.duckdb_select_pushdowns, SHOW_LONGLONG},
    {"Duckdb_wal_group_commits", (char *) show_wal_group_commits,
     SHOW_SIMPLE_FUNC},
    {"Duckdb_wal_group_syncs", (char *) show_wal_group_syncs,
     SHOW_SIMPLE_FUNC},
    {NullS, NullS, SHOW_LONG}};

static struct st_mysql_storage_engine duckdb_storage_engine= {
    MYSQL_HANDLERTON_INTERFACE_VERSION};

extern Plugin_function plugin_descriptor_function_run_in_duckdb;
extern Plugin_function plugin_descriptor_function_quack_bridge_test;

/*
  Wrapper functions from duckdb_udf_wrappers.cc: SQL function (= plugin) name
  and description.  The table generates both the extern declarations and the
  plugin descriptors below.
*/
#define DUCKDB_WRAPPER_FUNCTIONS(X)                                           \
  X(duckdb_load_parquet, "DUCKDB_LOAD_PARQUET",                               \
    "Load a parquet file (local or remote) into a DuckDB table")              \
  X(duckdb_load_csv, "DUCKDB_LOAD_CSV",                                       \
    "Load a CSV file into a DuckDB table")                                    \
  X(duckdb_load_json, "DUCKDB_LOAD_JSON",                                     \
    "Load a JSON file into a DuckDB table")                                   \
  X(duckdb_export_parquet, "DUCKDB_EXPORT_PARQUET",                           \
    "Write a DuckDB table to a local parquet file")                           \
  X(duckdb_export_csv, "DUCKDB_EXPORT_CSV",                                   \
    "Write a DuckDB table to a local CSV file")                               \
  X(duckdb_export_json, "DUCKDB_EXPORT_JSON",                                 \
    "Write a DuckDB table to a local JSON file")                              \
  X(duckdb_export_database, "DUCKDB_EXPORT_DATABASE",                         \
    "Export the whole DuckDB database to a local directory")                  \
  X(duckdb_checkpoint, "DUCKDB_CHECKPOINT",                                   \
    "Run CHECKPOINT (FORCE CHECKPOINT with argument 1) and report the "       \
    "database file size before and after")                                    \
  X(duckdb_analyze, "DUCKDB_ANALYZE",                                         \
    "Run ANALYZE on all DuckDB tables or on one table")                       \
  X(duckdb_file_size, "DUCKDB_FILE_SIZE",                                     \
    "Return the size in bytes of the DuckDB database file")                   \
  X(duckdb_setting, "DUCKDB_SETTING",                                         \
    "Return the value of a DuckDB setting")                                   \
  X(duckdb_loaded_extensions, "DUCKDB_LOADED_EXTENSIONS",                     \
    "List the loaded DuckDB extensions")

#define DUCKDB_DECLARE_FN(SYM, NAME, DESC)                                    \
  extern Plugin_function plugin_descriptor_function_##SYM;

#define DUCKDB_FN_ENTRY(SYM, NAME, DESC)                                      \
  , {MariaDB_FUNCTION_PLUGIN, &plugin_descriptor_function_##SYM, NAME,        \
     "MariaDB Foundation", DESC, PLUGIN_LICENSE_GPL, NULL, NULL,             \
     PLUGIN_HEX_VERSION, NULL, NULL, PLUGIN_VERSION,                          \
     MariaDB_PLUGIN_MATURITY_STABLE}

DUCKDB_WRAPPER_FUNCTIONS(DUCKDB_DECLARE_FN)

maria_declare_plugin(duckdb)
{
    MYSQL_STORAGE_ENGINE_PLUGIN,
    &duckdb_storage_engine,
    "DUCKDB",
    "drrtuy,lfedorov",
    "DuckDB storage engine",
    PLUGIN_LICENSE_GPL,
    duckdb_init_func,              /* Plugin Init */
    duckdb_deinit_func,            /* Plugin Deinit */
    PLUGIN_HEX_VERSION,            /* version number (2.0) */
    duckdb_status_variables,       /* status variables */
    duckdb_system_variables,       /* system variables */
    PLUGIN_VERSION,                /* string version */
    MariaDB_PLUGIN_MATURITY_STABLE /* maturity */
},
{
    MariaDB_FUNCTION_PLUGIN,
    &plugin_descriptor_function_run_in_duckdb,
    "RUN_IN_DUCKDB",
    "drrtuy,lfedorov",
    "Execute a SQL query in DuckDB and return the result as a string",
    PLUGIN_LICENSE_GPL,
    NULL,                          /* Plugin Init */
    NULL,                          /* Plugin Deinit */
    PLUGIN_HEX_VERSION,            /* version number (2.0) */
    NULL,                          /* status variables */
    NULL,                          /* system variables */
    PLUGIN_VERSION,                /* string version */
    MariaDB_PLUGIN_MATURITY_STABLE /* maturity */
},
{
    MariaDB_FUNCTION_PLUGIN,
    &plugin_descriptor_function_quack_bridge_test,
    "QUACK_BRIDGE_TEST",
    "drrtuy,lfedorov",
    "Check MariaDB grants through the Quack bridge (tests only)",
    PLUGIN_LICENSE_GPL,
    NULL,                          /* Plugin Init */
    NULL,                          /* Plugin Deinit */
    0x0200,                        /* version number (2.0) */
    NULL,                          /* status variables */
    NULL,                          /* system variables */
    "1.0",                         /* string version */
    MariaDB_PLUGIN_MATURITY_STABLE /* maturity */
}
DUCKDB_WRAPPER_FUNCTIONS(DUCKDB_FN_ENTRY)
maria_declare_plugin_end;
