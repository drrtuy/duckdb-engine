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

/* Global status counters */
struct duckdb_status_t
{
  ulonglong duckdb_rows_insert;
  ulonglong duckdb_rows_update;
  ulonglong duckdb_rows_delete;
  ulonglong duckdb_rows_insert_in_batch;
  ulonglong duckdb_rows_update_in_batch;
  ulonglong duckdb_rows_delete_in_batch;
  ulonglong duckdb_commit;
  ulonglong duckdb_rollback;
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
static const char *const apply_group_needs_position=
    "duckdb_apply_group_size > 1 needs duckdb_apply_track_position=ON";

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

static bool apply_grouping(THD *thd)
{
  return apply_group_size > 1 && myduck::thd_is_replication_applier(thd) &&
         opt_slave_parallel_threads == 0;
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
                  "the restart reloads the committed position; otherwise set "
                  "gtid_slave_pos from main.mdb_apply_pos before START SLAVE.",
                  (unsigned long long) txns, why);
}

static std::mutex group_reg_mutex;
static std::set<myduck::DuckdbThdContext *> group_ctxs;
static std::thread group_idle_thread;
static std::atomic<bool> group_idle_stop{false};
static std::once_flag group_idle_once;

static void group_idle_loop()
{
  while (!group_idle_stop.load())
  {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    ulonglong now= my_hrtime().val;
    std::lock_guard<std::mutex> reg(group_reg_mutex);
    for (auto *ctx : group_ctxs)
    {
      if (!ctx->group_pending || ctx->in_txn || ctx->group_failed ||
          ctx->group_missing ||
          now - ctx->last_commit_us < apply_group_ms * 1000)
        continue;
      std::unique_lock<std::mutex> lk(ctx->group_mtx, std::try_to_lock);
      if (!lk.owns_lock() || ctx->in_txn || !ctx->group_pending)
        continue;
      std::string error_msg;
      uint64_t missing_rows= 0;
      if (ctx->flush_appenders(error_msg, &missing_rows, applier_idempotent()))
      {
        sql_print_error("DuckDB: idle flush of %llu grouped applied "
                        "transaction(s) failed: %s",
                        (unsigned long long) ctx->group_pending,
                        error_msg.c_str());
        ctx->group_failed= true;
        continue;
      }
      if (missing_rows && slave_exec_mode_options == SLAVE_EXEC_MODE_STRICT)
      {
        ctx->group_missing= missing_rows;
        continue;
      }
      if (ctx->write_apply_pos(error_msg) ||
          ctx->duckdb_trans_commit(error_msg))
      {
        sql_print_error("DuckDB: idle commit of %llu grouped applied "
                        "transaction(s) failed: %s",
                        (unsigned long long) ctx->group_pending,
                        error_msg.c_str());
        ctx->group_failed= true;
        continue;
      }
      ctx->group_pending= 0;
    }
  }
}

static void group_register(myduck::DuckdbThdContext *ctx)
{
  std::call_once(group_idle_once, [] {
    group_idle_thread= std::thread(group_idle_loop);
  });
  std::lock_guard<std::mutex> reg(group_reg_mutex);
  group_ctxs.insert(ctx);
}

static void group_unregister(myduck::DuckdbThdContext *ctx)
{
  std::lock_guard<std::mutex> reg(group_reg_mutex);
  group_ctxs.erase(ctx);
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
  if (apply_grouping(thd))
    return 0;
  if (all || !thd_test_options(thd, OPTION_NOT_AUTOCOMMIT | OPTION_BEGIN))
  {
    std::string error_msg;
    uint64_t missing_rows= 0;
    auto *ctx= get_duckdb_context(thd);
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

    if (apply_track_position && myduck::thd_is_replication_applier(thd) &&
        opt_slave_parallel_threads == 0)
    {
      myduck::thd_applier_gtid(thd, &ctx->pos_domain, &ctx->pos_server,
                               &ctx->pos_seq);
      ctx->pos_valid= true;
    }

    if (apply_grouping(thd))
    {
      ulonglong now= my_hrtime().val;
      if (!ctx->group_pending)
        ctx->group_start_us= now;
      ctx->group_pending++;
      if (ctx->group_failed)
      {
        group_lost(ctx->group_pending - 1, "an idle group flush failed");
        ctx->group_failed= false;
        ctx->group_missing= 0;
        ctx->group_pending= 0;
        ctx->txn_force_commit= false;
        my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC,
                 "idle group flush failed, see error log", "DuckDB");
        ctx->duckdb_trans_rollback(error_msg);
        return 1;
      }
      if (ctx->group_pending < apply_group_size &&
          now - ctx->group_start_us < apply_group_ms * 1000 &&
          !ctx->group_missing &&
          !ctx->txn_force_commit && !ctx->gtid_pos_needs_commit())
      {
        std::lock_guard<std::mutex> g(ctx->group_mtx);
        ctx->txn_mark();
        ctx->last_commit_us= now;
        ctx->in_txn= false;
        return 0;
      }
    }
    uint64_t group_txns= ctx->group_pending ? ctx->group_pending : 1;
    ctx->group_pending= 0;
    ctx->txn_force_commit= false;

    std::vector<std::string> gtid_tables;
    if (myduck::thd_is_replication_applier(thd) &&
        opt_slave_parallel_threads == 0)
      ctx->collect_gtid_pos_tables(gtid_tables);

    /* Safety net: flush if prepare() was not called (no 2PC).
       This is a no-op when appenders were already flushed. */
    uint64_t missing_rows= 0;
    if (duckdb_applier_flush(thd, ctx, error_msg, &missing_rows))
    {
      group_lost(group_txns - 1, "the group flush failed");
      duckdb_report_trx_error(HA_DUCKDB_APPEND_ERROR, error_msg);
      ctx->duckdb_trans_rollback(error_msg);
      return 1;
    }
    missing_rows+= ctx->group_missing;
    ctx->group_missing= 0;
    if (duckdb_strict_apply_missing(thd, missing_rows))
    {
      group_lost(group_txns - 1, "rows to update or delete were missing");
      ctx->duckdb_trans_rollback(error_msg);
      return 1;
    }

    if (!gtid_tables.empty())
    {
      ctx->gtid_rows_since_prune+= group_txns;
      if (ctx->gtid_rows_since_prune >= 1000)
      {
        ctx->gtid_rows_since_prune= 0;
        if (ctx->prune_gtid_pos_tables(gtid_tables, error_msg))
        {
          group_lost(group_txns - 1, "pruning the position table failed");
          duckdb_report_trx_error(HA_ERR_GENERIC, error_msg);
          ctx->duckdb_trans_rollback(error_msg);
          return 1;
        }
      }
    }

    if (ctx->write_apply_pos(error_msg))
    {
      group_lost(group_txns - 1, "writing the apply position failed");
      duckdb_report_trx_error(HA_ERR_GENERIC, error_msg);
      ctx->duckdb_trans_rollback(error_msg);
      return 1;
    }

    if (ctx->duckdb_trans_commit(error_msg))
    {
      group_lost(group_txns - 1, "the DuckDB commit failed");
      duckdb_report_trx_error(HA_ERR_GENERIC, error_msg);
      ctx->duckdb_trans_rollback(error_msg);
      apply_holders_release(thd, ctx);
      return 1;
    }
    if (!gtid_tables.empty())
      ctx->gtid_pos_durable= true;
    ctx->txn_direct= false;
    apply_holders_release(thd, ctx);
    if (ctx->in_txn)
    {
      std::lock_guard<std::mutex> g(ctx->group_mtx);
      ctx->in_txn= false;
    }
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
    ctx->txn_force_commit= false;
    if (ctx->group_pending && apply_grouping(thd) && !ctx->group_failed &&
        !ctx->txn_rollback_to_mark())
    {
      sql_print_information("DuckDB: rolled back the current applied "
                            "transaction only; %llu grouped transaction(s) "
                            "stay pending",
                            (unsigned long long) ctx->group_pending);
      std::lock_guard<std::mutex> g(ctx->group_mtx);
      ctx->in_txn= false;
      return 0;
    }
    if (ctx->group_pending)
    {
      sql_print_warning("DuckDB: rollback discards %llu grouped applied "
                        "transaction(s); the replica may diverge",
                        (unsigned long long) ctx->group_pending);
      group_lost(ctx->group_pending, "the current transaction could not be "
                                     "rolled back on its own");
      ctx->group_pending= 0;
    }
    ctx->txn_direct= false;
    ctx->group_failed= false;
    ctx->group_missing= 0;
    if (ctx->in_txn)
    {
      std::lock_guard<std::mutex> g(ctx->group_mtx);
      ctx->in_txn= false;
    }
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
    group_unregister(ctx);
    {
      std::lock_guard<std::mutex> g(ctx->group_mtx);
      if (ctx->group_pending)
      {
        std::string error_msg;
        uint64_t missing_rows= ctx->group_missing;
        bool failed= ctx->group_failed ||
                     ctx->flush_appenders(error_msg, &missing_rows,
                                          applier_idempotent());
        if (!failed && missing_rows &&
            slave_exec_mode_options == SLAVE_EXEC_MODE_STRICT)
        {
          failed= true;
          error_msg= "rows to delete or update are missing";
        }
        if (failed || ctx->write_apply_pos(error_msg) ||
            ctx->duckdb_trans_commit(error_msg))
        {
          sql_print_error("DuckDB: flush of %llu grouped applied transaction(s) "
                          "at disconnect failed, group discarded: %s",
                          (unsigned long long) ctx->group_pending,
                          error_msg.c_str());
          group_lost(ctx->group_pending, "the disconnect flush failed");
          ctx->duckdb_trans_rollback(error_msg);
        }
        ctx->group_pending= 0;
        ctx->group_failed= false;
        ctx->group_missing= 0;
      }
    }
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
    my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC,
             "grouped applied transactions were discarded earlier; restart "
             "the server, see the error log",
             "DuckDB");
    return HA_ERR_GENERIC;
  }
  auto *ctx= get_duckdb_context(thd);
  ctx->force_mixed= apply_grouping(thd);
  if (ctx->force_mixed && !ctx->in_txn)
  {
    group_register(ctx);
    std::lock_guard<std::mutex> g(ctx->group_mtx);
    ctx->in_txn= true;
  }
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

static int duckdb_group_barrier(THD *thd, bool ddl)
{
  if (!apply_grouping(thd))
    return 0;
  auto *ctx= get_duckdb_context(thd);
  if (ddl)
    ctx->txn_force_commit= true;
  std::string error_msg;
  if (ctx->group_pending && !ctx->txn_touched() && !ctx->txn_direct &&
      !ctx->group_failed && !ctx->group_missing)
  {
    uint64_t missing_rows= 0;
    bool failed= false;
    if (duckdb_applier_flush(thd, ctx, error_msg, &missing_rows))
    {
      duckdb_report_trx_error(HA_ERR_GENERIC, error_msg);
      failed= true;
    }
    else if (duckdb_strict_apply_missing(thd, missing_rows))
      failed= true;
    else if (ctx->write_apply_pos(error_msg) ||
             ctx->duckdb_trans_commit(error_msg))
    {
      duckdb_report_trx_error(HA_ERR_GENERIC, error_msg);
      failed= true;
    }
    if (failed)
    {
      group_lost(ctx->group_pending, "the flush before a direct write failed");
      ctx->group_pending= 0;
      ctx->duckdb_trans_rollback(error_msg);
      return HA_ERR_GENERIC;
    }
    ctx->group_pending= 0;
    apply_holders_release(thd, ctx);
    if (ctx->duckdb_trans_begin(error_msg))
    {
      my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC, error_msg.c_str(),
               "DuckDB");
      return HA_ERR_GENERIC;
    }
  }
  else if (ctx->txn_touched() || ctx->group_pending)
  {
    if (ctx->flush_appenders(error_msg, nullptr, applier_idempotent()))
    {
      my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC, error_msg.c_str(),
               "DuckDB");
      return HA_ERR_GENERIC;
    }
  }
  ctx->txn_direct= true;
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

  if (apply_group_size > 1 && !apply_track_position)
  {
    sql_print_error("DuckDB: %s; duckdb_apply_group_size is set to 1",
                    apply_group_needs_position);
    apply_group_size= 1;
  }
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
  group_idle_stop.store(true);
  if (group_idle_thread.joinable())
    group_idle_thread.join();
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
  bool any= false;
  for (uint k= 0; k < table->s->keys && !any; k++)
    any= key_checkable(table->key_info + k);
  if (!any)
    return false;
  if (table->s->db.length == 5 && !memcmp(table->s->db.str, "mysql", 5))
    return false;
  if (myduck::thd_is_row_injection(ha_thd()) && applier_idempotent())
    return false;
  return true;
}

bool ha_duckdb::pk_bound_usable() const
{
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
  longlong v= pk_value(rec);
  Pk_bound *bound= pk_bound();
  longlong cur= bound->max.load();
  while (v > cur && !bound->max.compare_exchange_weak(cur, v))
  {
  }
}

bool ha_duckdb::pk_above_bound(const uchar *rec)
{
  if (!pk_bound_usable())
    return false;
  uint64_t epoch= myduck::external_write_epoch.load();
  Pk_bound *bound= pk_bound();
  if (bound->epoch.load() != epoch)
  {
    Field *f= table->key_info[table->s->primary_key].key_part[0].field;
    std::string col=
        quote_duckdb_identifier(f->field_name.str, f->field_name.length);
    std::string query= "SELECT max(" + col + ") FROM " + qualified_name();
    auto conn= myduck::DuckdbManager::CreateConnection();
    auto result= myduck::duckdb_query(*conn, query);
    if (result->HasError() || !result->RowCount())
      return false;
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
  auto conn= myduck::DuckdbManager::CreateConnection();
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
      store_chunk_row(table->record[0], *chunk, reader, 0, false);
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

  ret= check_unique_update(old_row, new_row);
  if (ret)
    DBUG_RETURN(ret);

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

bool ha_duckdb::key_part_pushable(const KEY_PART_INFO *kp) const
{
  if (!kp->field)
    return false;
  switch (kp->field->real_type())
  {
  case MYSQL_TYPE_TINY:
  case MYSQL_TYPE_SHORT:
  case MYSQL_TYPE_INT24:
  case MYSQL_TYPE_LONG:
  case MYSQL_TYPE_LONGLONG:
    return !(kp->key_part_flag & (HA_BLOB_PART | HA_VAR_LENGTH_PART));
  default:
    return false;
  }
}

ulong ha_duckdb::index_flags(uint inx, uint part, bool all_parts) const
{
  if (inx != table_share->primary_key || inx >= table_share->keys)
    return 0;
  const KEY &key= table_share->key_info[inx];
  uint last= all_parts ? key.user_defined_key_parts - 1 : part;
  for (uint i= 0; i <= last && i < key.user_defined_key_parts; i++)
    if (!key_part_pushable(&key.key_part[i]))
      return 0;
  return HA_READ_NEXT | HA_READ_RANGE;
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
  DBUG_RETURN(0);
}

static void append_key_value(std::string &out, Field *field, const uchar *v)
{
  if (field->flags & UNSIGNED_FLAG)
    out+= std::to_string((ulonglong) field->val_int(v));
  else
    out+= std::to_string(field->val_int(v));
}

int ha_duckdb::run_key_query(const std::string &where, bool order)
{
  std::string query= "SELECT * FROM " +
                     quote_duckdb_identifier(std::string(
                         table->s->db.str, table->s->db.length)) +
                     "." +
                     quote_duckdb_identifier(std::string(
                         table->s->table_name.str,
                         table->s->table_name.length));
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
  current_chunk.reset();
  current_row_index= 0;
  m_paged= false;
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

int ha_duckdb::key_lookup(const uchar *key, key_part_map keypart_map,
                          enum ha_rkey_function find_flag,
                          const key_range *end_key, bool order)
{
  KEY *key_info= table->key_info + active_index;
  m_idx_reading= false;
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

  std::string where;
  auto add= [&where](const std::string &c) {
    if (!where.empty())
      where+= " AND ";
    where+= c;
  };
  bool exact= find_flag == HA_READ_KEY_EXACT || find_flag == HA_READ_PREFIX;
  if (key)
  {
    const uchar *p= m_lo_key.data();
    uint used= 0;
    for (uint i= 0; i < key_info->user_defined_key_parts && used < m_lo_len;
         i++)
    {
      KEY_PART_INFO *kp= key_info->key_part + i;
      bool is_null= kp->null_bit && *p;
      const uchar *v= p + (kp->null_bit ? 1 : 0);
      used+= kp->store_length;
      p+= kp->store_length;
      if (!key_part_pushable(kp))
        break;
      std::string col= quote_duckdb_identifier(std::string(
          kp->field->field_name.str, kp->field->field_name.length));
      if (exact)
      {
        if (is_null)
          add(col + " IS NULL");
        else
        {
          std::string c= col + " = ";
          append_key_value(c, kp->field, v);
          add(c);
        }
        continue;
      }
      if (is_null)
        break;
      bool single= used >= m_lo_len;
      std::string c= col + (find_flag == HA_READ_AFTER_KEY && single ? " > "
                                                                      : " >= ");
      append_key_value(c, kp->field, v);
      add(c);
      break;
    }
  }
  if (end_key)
  {
    KEY_PART_INFO *kp= key_info->key_part;
    bool is_null= kp->null_bit && *end_key->key;
    if (key_part_pushable(kp) && !is_null)
    {
      bool single= kp->store_length >= end_key->length;
      std::string c=
          quote_duckdb_identifier(std::string(kp->field->field_name.str,
                                              kp->field->field_name.length)) +
          (end_key->flag == HA_READ_BEFORE_KEY && single ? " < " : " <= ");
      append_key_value(c, kp->field,
                       end_key->key + (kp->null_bit ? 1 : 0));
      add(c);
    }
  }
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

int ha_duckdb::index_read_map(uchar *buf, const uchar *key,
                              key_part_map keypart_map,
                              enum ha_rkey_function find_flag)
{
  DBUG_ENTER("ha_duckdb::index_read_map");
  end_range= nullptr;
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
  int err= start_key ? key_lookup(start_key->key, start_key->keypart_map,
                                  start_key->flag, end_range, sorted)
                     : key_lookup(nullptr, 0, HA_READ_KEY_OR_NEXT, end_range,
                                  sorted);
  if (err)
    DBUG_RETURN(err);
  DBUG_RETURN(next_in_key_range(table->record[0]));
}

int ha_duckdb::read_range_next()
{
  DBUG_ENTER("ha_duckdb::read_range_next");
  DBUG_RETURN(next_in_key_range(table->record[0]));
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
  auto *ctx= get_duckdb_context(ha_thd());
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
    reader.store(table->field[col_idx], col_idx, row, thd);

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
  uint saved_index= active_index;
  auto saved_lo= m_lo_key;
  uint saved_lo_len= m_lo_len;
  enum ha_rkey_function saved_flag= m_lo_flag;
  key_range *saved_end= end_range;
  active_index= pk;
  end_range= nullptr;
  int err= key_lookup(pos, HA_WHOLE_KEY, HA_READ_KEY_EXACT, nullptr, false);
  if (!err)
    err= next_in_key_range(buf);
  if (err == HA_ERR_END_OF_FILE)
    err= HA_ERR_KEY_NOT_FOUND;
  query_result= std::move(saved_result);
  current_chunk= std::move(saved_chunk);
  m_reader= std::move(saved_reader);
  current_row_index= saved_row;
  m_idx_reading= saved_reading;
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

int ha_duckdb::direct_delete_rows_init()
{
  DBUG_ENTER("ha_duckdb::direct_delete_rows_init");
  if (myduck::thd_dml_has_order_or_limit(ha_thd()) ||
      myduck::thd_has_narrow_decimal_math(ha_thd()))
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

ha_rows ha_duckdb::records_in_range(uint, const key_range *, const key_range *,
                                    page_range *)
{
  DBUG_ENTER("ha_duckdb::records_in_range");
  DBUG_RETURN(10);
}

/* ----- DDL operations ----- */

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
  auto query_result= myduck::duckdb_query(ctx->get_connection(), query);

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

  auto query_result= myduck::duckdb_query(ctx->get_connection(), query);

  if (query_result->HasError())
    DBUG_RETURN(HA_DUCKDB_RENAME_ERROR);

  key_filters_forget(from, false);
  key_filters_forget(to, false);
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

  if (convertors.empty())
    DBUG_RETURN(false);

  std::vector<std::string> statements;
  for (auto &conv : convertors)
  {
    if (!conv || conv->check())
      DBUG_RETURN(true);

    std::string sql= conv->translate();
    if (!sql.empty())
      statements.push_back(std::move(sql));
  }

  if (statements.empty())
    DBUG_RETURN(false);

  /* A single MariaDB ALTER TABLE can produce multiple DuckDB statements.
     Execute the generated operations atomically on a dedicated connection. */
  auto con= myduck::DuckdbManager::CreateConnection();
  auto query_result= myduck::duckdb_query(*con, "BEGIN");
  if (query_result->HasError())
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC,
             query_result->GetError().c_str(), "DuckDB");
    DBUG_RETURN(true);
  }

  for (const auto &sql : statements)
  {
    query_result= myduck::duckdb_query(*con, sql);
    if (query_result->HasError())
    {
      std::string error= query_result->GetError();
      myduck::duckdb_query(*con, "ROLLBACK");
      my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC, error.c_str(), "DuckDB");
      DBUG_RETURN(true);
    }
  }

  query_result= myduck::duckdb_query(*con, "COMMIT");
  if (query_result->HasError())
  {
    std::string error= query_result->GetError();
    if (con->HasActiveTransaction())
      myduck::duckdb_query(*con, "ROLLBACK");
    my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC, error.c_str(), "DuckDB");
    DBUG_RETURN(true);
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
  if (size > 1 && !apply_track_position)
  {
    my_printf_error(ER_UNKNOWN_ERROR, "%s", MYF(0), apply_group_needs_position);
    return 1;
  }
  *static_cast<ulonglong *>(save)= (ulonglong) size;
  return 0;
}

static int check_apply_track_position(THD *, struct st_mysql_sys_var *,
                                      void *save,
                                      struct st_mysql_value *value)
{
  long long on;
  if (value->value_type(value) == MYSQL_VALUE_TYPE_STRING)
  {
    char buf[8];
    int len= sizeof(buf);
    const char *str= value->val_str(value, buf, &len);
    if (!str)
      return 1;
    if (!strcasecmp(str, "ON") || !strcasecmp(str, "TRUE") || !strcmp(str, "1"))
      on= 1;
    else if (!strcasecmp(str, "OFF") || !strcasecmp(str, "FALSE") ||
             !strcmp(str, "0"))
      on= 0;
    else
      return 1;
  }
  else if (value->val_int(value, &on) || (on != 0 && on != 1))
    return 1;
  if (!on && apply_group_size > 1)
  {
    my_printf_error(ER_UNKNOWN_ERROR, "%s", MYF(0), apply_group_needs_position);
    return 1;
  }
  *static_cast<my_bool *>(save)= (my_bool) on;
  return 0;
}

static MYSQL_SYSVAR_ULONGLONG(apply_group_size, apply_group_size,
                              PLUGIN_VAR_RQCMDARG,
                              "Serial replica: commit up to this many applied "
                              "transactions in one DuckDB transaction (1 = off). "
                              "Values above 1 need duckdb_apply_track_position",
                              check_apply_group_size, NULL, 1, 1, 1000000, 0);

static MYSQL_SYSVAR_ULONGLONG(scan_page_rows, scan_page_rows,
                              PLUGIN_VAR_RQCMDARG,
                              "Rows read per DuckDB query by a full table "
                              "scan through the handler; 0 reads the whole "
                              "table in one query",
                              NULL, NULL, 524288, 0, ULONGLONG_MAX, 0);

static MYSQL_SYSVAR_ULONGLONG(apply_group_ms, apply_group_ms,
                              PLUGIN_VAR_RQCMDARG,
                              "Serial replica: maximum age of a group of "
                              "applied transactions in milliseconds",
                              NULL, NULL, 200, 0, 600000, 0);

static MYSQL_SYSVAR_BOOL(apply_track_position, apply_track_position,
                         PLUGIN_VAR_RQCMDARG,
                         "Serial replica: store the last applied GTID in "
                         "DuckDB table main.mdb_apply_pos in the same DuckDB "
                         "transaction as the applied rows. Cannot be turned "
                         "off while duckdb_apply_group_size is above 1",
                         check_apply_track_position, NULL, FALSE);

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
    {"Duckdb_commit", (char *) &srv_duckdb_status.duckdb_commit,
     SHOW_LONGLONG},
    {"Duckdb_rollback", (char *) &srv_duckdb_status.duckdb_rollback,
     SHOW_LONGLONG},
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
     MariaDB_PLUGIN_MATURITY_GAMMA}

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
    MariaDB_PLUGIN_MATURITY_GAMMA  /* maturity */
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
    MariaDB_PLUGIN_MATURITY_GAMMA  /* maturity */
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
    MariaDB_PLUGIN_MATURITY_GAMMA  /* maturity */
}
DUCKDB_WRAPPER_FUNCTIONS(DUCKDB_FN_ENTRY)
maria_declare_plugin_end;
