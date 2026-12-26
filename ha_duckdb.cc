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

#define MYSQL_SERVER 1
#include "ha_duckdb.h"

#include <algorithm>
#include <functional>
#include <map>
#include <set>
#include <cctype>
#include <string>
#include <utility>
#include <vector>

#include <my_global.h>
#include <mysql/plugin.h>
#include <mysql/plugin_function.h>
#include <mysql/service_kill_statement.h>
#include "bridge/bridge.h"
#include "duckdb_timezone.h"
#include "duckdb_manager.h"

#include <atomic>
#include <chrono>
#include <optional>
#include <thread>
#include "sql_class.h"
#include "sql_table.h"
#include "sql_acl.h"
#include "sql_parse.h"
#include "sp_head.h"
#include "sp_rcontext.h"
#include "sp_instr.h"
#include "rpl_rli.h"
#include "key.h"

#include "duckdb_manager.h"
#include "dt_stage.h"
#include "duckdb_context.h"
#include "duckdb_query.h"
#include "duckdb_mysql_compat.h"
#include "duckdb_charset_collation.h"
#include "duckdb_config.h"
#include "duckdb_foreign_key.h"
#include "duckdb_autoinc.h"
#include "duckdb_foreign_key_tables.h"
#include "duckdb_table_changes.h"
#include "duckdb_foreign_key_claims.h"
#include "sql_update.h"
#include "sql_select.h"
#include "sql_explain.h"
#include "duckdb_direct_dml.h"
#include "duckdb_change_log.h"
#include "duckdb_checkpoint.h"
#include "mariadb_checks.h"
#include "duckdb_commit_order.h"
#include "duckdb_log_sync.h"
#include "log.h"
#include "duckdb_types.h"
#include "duckdb_select.h"
#include "ddl_convertor.h"
#include "dml_convertor.h"
#include "row_helpers.h"
#include "ha_duckdb_pushdown.h"
#include "ha_duckdb_quack.h"
#include "duckdb_plugin_api.h"
#include "ha_table_exists_compat.h"
#include "duckdb/main/client_config.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/sequence_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parser/constraint.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/table_filter_set.hpp"
#include "duckdb/storage/data_table.hpp"
#include "duckdb/storage/table/row_group.hpp"
#include "duckdb/storage/table/row_group_segment_tree.hpp"
#include "duckdb/storage/table/scan_state.hpp"
#include "duckdb/transaction/duck_transaction.hpp"

extern duckdb_engine_api_v1 duckdb_engine_api;
int duckdb_plugin_api_init();
void duckdb_stop_cdc();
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

enum enum_commit_error_action { COMMIT_ERROR_WARNING, COMMIT_ERROR_ABORT };
static const char *commit_error_action_names[]= {"WARNING", "ABORT_SERVER",
                                                 NullS};
static TYPELIB commit_error_action_typelib=
    CREATE_TYPELIB_FOR(commit_error_action_names);
static ulong commit_error_action= COMMIT_ERROR_WARNING;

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

static bool ddl_recovery_done= false;

static int drop_at_once(duckdb::Connection &con, const std::string &db,
                        const std::string &table,
                        const std::string &log_change);

static bool finish_deferred_drops(duckdb::Connection &con,
                                  const std::string &log_table)
{
  bool waits= false;
  for (bool progress= true; progress;)
  {
    progress= waits= false;
    for (const auto &drop : myduck::change_log_unfinished_drops(con, log_table))
    {
      if (myduck::table_in_server(drop.db, drop.from) ||
          !myduck::find_in_catalog(con, drop.db, drop.from).exact)
        continue;
      auto children= myduck::duckdb_query(
          con, "SELECT 1 FROM duckdb_constraints() WHERE constraint_type="
               "'FOREIGN KEY' AND lower(schema_name)=" +
                   duckdb_lower_literal(drop.db) +
                   " AND lower(referenced_table)=" +
                   duckdb_lower_literal(drop.from) +
                   " AND lower(table_name)<>" +
                   duckdb_lower_literal(drop.from));
      if (children->HasError())
        children->ThrowError();
      auto chunk= children->Fetch();
      if (chunk && chunk->size())
        waits= true;
      else if (!drop_at_once(con, drop.db, drop.from, ""))
        progress= true;
    }
  }
  return waits;
}

static int duckdb_ddl_recovery_done(handlerton *)
{
  ddl_recovery_done= true;
  auto con= myduck::DuckdbManager::CreateConnection();
  if (!con)
    return 0;
  try
  {
    for (const auto &log_table : myduck::change_log_tables(*con))
    {
      if (finish_deferred_drops(*con, log_table))
        continue;
      auto result= myduck::duckdb_query(*con, "DROP TABLE " + log_table);
      if (result->HasError())
        sql_print_warning("DuckDB: dropping %s failed: %s", log_table.c_str(),
                          result->GetError().c_str());
    }
  }
  catch (const std::exception &e)
  {
    sql_print_warning("DuckDB: cleaning up after RENAME failed: %s", e.what());
  }
  return 0;
}

static int duckdb_check_version(handlerton *, const char *path,
                                const LEX_CUSTRING *, ulonglong)
{
  DatabaseTableNames table(path);
  auto con= myduck::DuckdbManager::CreateConnection();
  if (!con)
    return 1;
  try
  {
    std::string seq;
    for (const auto &log_table : myduck::change_log_tables(*con))
      if (myduck::change_log_find(
              *con, log_table, {table.db_name, table.table_name, ""}, true,
              &seq))
        return 0;
  }
  catch (const std::exception &e)
  {
    sql_print_error("DuckDB: reading the change log failed: %s", e.what());
  }
  return 1;
}

static bool deferred_drops_wait(THD *thd, ulonglong log_id)
{
  if (!get_duckdb_context(thd)->ddl_statement().postpones_drops)
    return false;
  try
  {
    return finish_deferred_drops(get_duckdb_context(thd)->get_connection(),
                                 myduck::change_log_table(log_id));
  }
  catch (const std::exception &e)
  {
    sql_print_error("DuckDB: finishing DROP DATABASE failed: %s", e.what());
    return true;
  }
}

static void end_ddl_statement(THD *thd)
{
  auto *ctx= get_duckdb_context(thd);
  auto &stmt= ctx->ddl_statement();
  if (stmt.state == myduck::DdlStatement::OPEN)
    stmt.state= myduck::DdlStatement::FAILED;
  stmt.uncommitted.clear();
  stmt.missing_key_indexes.clear();
  std::vector<ulonglong> left;
  for (ulonglong log_id : stmt.logs)
  {
    if (deferred_drops_wait(thd, log_id))
      continue;
    auto result= myduck::duckdb_query(
        ctx->get_connection(), myduck::change_log_drop_query(log_id));
    if (!result->HasError())
      continue;
    left.push_back(log_id);
    sql_print_warning("DuckDB: dropping the change log failed: %s",
                      result->GetError().c_str());
  }
  stmt.logs= left;
}

static myduck::DdlStatement &begin_ddl_statement(THD *thd)
{
  auto &stmt= get_duckdb_context(thd)->ddl_statement();
  if (stmt.query_id != thd->query_id)
  {
    end_ddl_statement(thd);
    const std::vector<ulonglong> logs= stmt.logs;
    stmt= {};
    stmt.logs= logs;
    stmt.query_id= thd->query_id;
    stmt.log_id= myduck::next_change_log_id();
  }
  return stmt;
}

static bool creates_with_rows(THD *thd)
{
  return thd->lex->sql_command == SQLCOM_CREATE_TABLE &&
         thd->lex->first_select_lex()->item_list.elements;
}

static bool log_uncommitted_ddl(THD *thd, std::string &error)
{
  auto *ctx= get_duckdb_context(thd);
  auto &stmt= ctx->ddl_statement();
  auto result= myduck::duckdb_query(
      ctx->get_connection(),
      myduck::change_log_write_query(stmt.log_id, stmt.uncommitted, true));
  if (!result->HasError())
    return false;
  error= result->GetError();
  return true;
}

static bool commit_ddl(THD *thd, std::string &error)
{
  auto *ctx= get_duckdb_context(thd);
  auto &stmt= ctx->ddl_statement();
  for (const auto &[table, exprs] : stmt.missing_key_indexes)
  {
    auto result= myduck::duckdb_query(
        ctx->get_connection(),
        pk_index_create_stmt(table.first, table.second, exprs));
    if (result->HasError())
    {
      error= result->GetError();
      return true;
    }
  }
  stmt.missing_key_indexes.clear();
  if (stmt.uncommitted.empty())
    return ctx->duckdb_trans_commit(error);
  if (log_uncommitted_ddl(thd, error) || ctx->duckdb_trans_commit(error))
    return true;
  for (const auto &change : stmt.uncommitted)
    if (!change.to.empty() && change.to[0] != '#')
      myduck::note_replaced_table(change.db, change.to);
  stmt.keep_log();
  stmt.uncommitted.clear();
  stmt.state= myduck::DdlStatement::COMMITTED;
  return false;
}

static void end_ddl_unless_undoable(THD *thd)
{
  const auto &stmt= get_duckdb_context(thd)->ddl_statement();
  if (stmt.query_id != thd->query_id || stmt.finished ||
      thd->lex->sql_command != SQLCOM_CREATE_TABLE)
    end_ddl_statement(thd);
}

static int finish_own_transaction(THD *thd, int error)
{
  auto *ctx= get_duckdb_context(thd);
  std::string error_msg;
  if (!error)
  {
    if (ctx->duckdb_trans_invalidated())
      error_msg= "the transaction was aborted by an earlier error";
    else if (!ctx->duckdb_trans_commit(error_msg))
      return 0;
    my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC, error_msg.c_str(),
             "DuckDB");
    error= HA_ERR_GENERIC;
  }
  if (ctx->duckdb_trans_rollback(error_msg))
    sql_print_warning("DuckDB: rollback of a failed statement failed: %s",
                      error_msg.c_str());
  return error;
}

/* ----- Transaction callbacks ----- */

static bool open_duckdb_after_recovery();

/**
  Fail a prepare or a commit of a transaction that an earlier DuckDB error
  invalidated and that has changes in DuckDB: DuckDB would roll it back
  silently. In a two-phase commit this must happen in prepare, before the
  binlog and the other engines commit.

  Only a transaction with changes needs the check. The read-write flag of a
  failed top-level statement is dropped with the statement, so a transaction
  whose only DuckDB statement failed has nothing to lose, and the other engines
  must still be able to commit. Its silent rollback is harmless.

  @return true on error, the error is reported.
*/
static bool duckdb_transaction_invalid(THD *thd)
{
  Ha_trx_info *stmt_info= &thd->ha_data[duckdb_hton->slot].ha_info[0];
  Ha_trx_info *all_info= &thd->ha_data[duckdb_hton->slot].ha_info[1];
  if (!(stmt_info->is_started() && stmt_info->is_trx_read_write()) &&
      !(all_info->is_started() && all_info->is_trx_read_write()))
    return false;

  if (!get_duckdb_context(thd)->duckdb_trans_invalidated())
    return false;

  my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC,
           "the transaction was aborted by an earlier error and is rolled "
           "back, its changes in DuckDB are lost: TransactionContext Error: "
           "Current transaction is aborted",
           "DuckDB");
  return true;
}

static int undo_statement(THD *thd)
{
  auto *ctx= get_duckdb_context(thd);
  const bool reads= !thd->ha_data[duckdb_hton->slot].ha_info[0].is_trx_read_write();
  if (reads)
    ctx->forget_statement_savepoint();
  /* A failed query costs DuckDB only the snapshot if nothing has changed yet */
  if ((reads && !ctx->has_lost_snapshot()) ||
      ctx->ddl_statement().query_id == thd->query_id ||
      (ctx->has_buffered_rows() && ctx->rows_in_order()))
    return 0;
  std::string error_msg;
  if (!ctx->undo_statement(error_msg))
    return 0;
  my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC, error_msg.c_str(), "DuckDB");
  return 1;
}

/**
  Whether prepare() commits the transaction in DuckDB, see CommitOrder. DDL has
  its own order of steps. The plugin stores its position in the source in
  the transaction, and Galera and a binary log inside an engine have their own
  recovery.
*/
static bool commits_in_prepare(THD *thd)
{
#if MYSQL_VERSION_ID >= 120300
  if (opt_binlog_engine_hton)
    return false;
#endif
  auto *ctx= get_duckdb_context(thd);
  return !myduck::CdcStage::Active() && !WSREP(thd) &&
         !(thd->variables.option_bits & OPTION_GTID_BEGIN) &&
         ctx->ddl_statement().query_id != thd->query_id &&
         !ctx->duckdb_trans_invalidated() &&
         thd->transaction->implicit_xid.get_my_xid() &&
         myduck::has_changes(ctx->get_connection());
}

/**
  Write everything to the file of the binary log cache now, while an error only
  rolls the transaction back.
  @param[out] size  how much there is for the binary log
*/
static bool flush_log_cache(THD *thd, my_off_t &size)
{
  if (thd->binlog_flush_pending_rows_event(true, false) ||
      thd->binlog_flush_pending_rows_event(true, true))
    return true;
#ifdef WITH_WSREP
  size= 0;
  for (bool transactional : {false, true})
  {
    IO_CACHE *cache= wsrep_get_cache(thd, transactional);
    if (!cache)
      continue;
    if (cache->pos_in_file && flush_io_cache(cache))
    {
      my_error(ER_ERROR_ON_WRITE, MYF(0), "the binary log cache", my_errno);
      return true;
    }
    size+= my_b_tell(cache);
  }
#else
  size= 1;
#endif
  return false;
}

/** See TransactionKind and register_with_server() */
static bool has_other_engines(const THD *thd, bool all)
{
  const Ha_trx_info *info= all ? thd->transaction->all.ha_list
                               : thd->transaction->stmt.ha_list;
  for (; info; info= info->next())
    if (info->ht() != duckdb_hton && info->is_trx_read_write() &&
        !(info->ht()->flags & HTON_NO_ROLLBACK))
      return true;
  return false;
}

/** Lets the server roll back a parallel applier that an earlier one waits for */
extern "C" int thd_rpl_deadlock_check(MYSQL_THD thd, MYSQL_THD other_thd);

static bool applies_in_parallel(const THD *thd)
{
  return thd->rgi_slave && thd->rgi_slave->is_parallel_exec;
}

/* THD::backup_commit_lock has different types in the versions of the server */
[[maybe_unused]] static void unlock_backup(THD *thd, MDL_ticket *&lock)
{
  thd->mdl_context.release_lock(lock);
  lock= nullptr;
}

[[maybe_unused]] static void unlock_backup(THD *thd, MDL_request *lock)
{
  if (lock->ticket)
    thd->mdl_context.release_lock(lock->ticket);
  lock->ticket= nullptr;
}

[[maybe_unused]] static void lock_backup(THD *thd, MDL_ticket *&lock)
{
  MDL_request request;
  MDL_REQUEST_INIT(&request, MDL_key::BACKUP, "", "", MDL_BACKUP_COMMIT,
                   MDL_EXPLICIT);
  thd->mdl_context.acquire_lock(&request, thd->variables.lock_wait_timeout);
  lock= request.ticket;
}

[[maybe_unused]] static void lock_backup(THD *thd, MDL_request *lock)
{
  thd->mdl_context.acquire_lock(lock, thd->variables.lock_wait_timeout);
}

/** Waits as the server does, so that KILL ends it */
class ApplierWait
{
public:
  /** @param id  see ParallelApply::Watch */
  ApplierWait(THD *thd, uint64_t id)
      : m_thd(thd), m_own(thd->wait_for_commit_ptr),
        m_watch(myduck::parallel_apply, thd->rgi_slave->parallel_entry, id,
                [this] {
                  mysql_mutex_lock(&m_own->LOCK_wait_commit);
                  m_is_over= true;
                  mysql_cond_signal(&m_own->COND_wait_commit);
                  mysql_mutex_unlock(&m_own->LOCK_wait_commit);
                })
  {
  }

  /** @param or_all_committed  whether to end when all earlier transactions have
                               committed in every engine */
  void wait(bool or_all_committed)
  {
    PSI_stage_info old_stage;
    mysql_mutex_lock(&m_own->LOCK_wait_commit);
    m_thd->ENTER_COND(&m_own->COND_wait_commit, &m_own->LOCK_wait_commit,
                      &stage_waiting_for_prior_transaction_to_commit,
                      &old_stage);
    while (!m_is_over && !m_thd->check_killed(1) &&
           !(or_all_committed &&
             !m_own->waitee.load(std::memory_order_relaxed)))
      mysql_cond_wait(&m_own->COND_wait_commit, &m_own->LOCK_wait_commit);
    m_thd->EXIT_COND(&old_stage);
  }

private:
  THD *m_thd;
  wait_for_commit *m_own;
  bool m_is_over= false;
  myduck::ParallelApply::Watch m_watch;
};

/** Whether the previous transaction of the source is in the binary log's queue */
static bool previous_is_queued(wait_for_commit *own)
{
  mysql_mutex_lock(&own->LOCK_wait_commit);
  const wait_for_commit *previous= own->waitee.load(std::memory_order_relaxed);
  const bool queued= previous && previous->commit_started;
  mysql_mutex_unlock(&own->LOCK_wait_commit);
  return queued;
}

/**
  Parallel appliers commit in the order of the source. This waits until all earlier
  transactions of the source have committed in DuckDB. They wait for no lock of this
  one any more then, although the binary log may lack them still. So several can
  share a sync of each log.
  @param trusts_queue  whether a place in the queue of the binary log is enough
  @param is_strict     whether the numbers of the source have to grow
*/
static int wait_for_earlier_commits(THD *thd, bool trusts_queue, bool is_strict)
{
  wait_for_commit *own= thd->wait_for_commit_ptr;
  if (!applies_in_parallel(thd) || !own ||
      !own->waitee.load(std::memory_order_acquire))
    return thd->wait_for_prior_commit();
  const uint64_t previous= thd->rgi_slave->wait_commit_sub_id;
  const auto position= myduck::applied_position(thd);
  /* As in wait_for_prior_commit(): the earlier ones can need this lock */
  const bool had_backup_lock= thd->backup_commit_lock != nullptr;
  if (had_backup_lock)
    unlock_backup(thd, thd->backup_commit_lock);
  const auto have_committed= [&] {
    return myduck::parallel_apply.last_committed(position.domain).id >= previous;
  };
  bool committed;
  {
    ApplierWait wait(thd, previous);
    committed= have_committed() || (trusts_queue && previous_is_queued(own));
    if (!committed)
    {
      wait.wait(true);
      committed= have_committed();
    }
  }
  if (is_strict && myduck::parallel_apply.last_committed(position.domain).seq_no >=
                       position.seq_no)
    committed= false;
  if (had_backup_lock)
    lock_backup(thd, thd->backup_commit_lock);
  return committed && !thd->killed ? 0 : thd->wait_for_prior_commit();
}

/** The rest of that wait, in which a KILL would come too late */
static void wait_until_previous_cannot_fail(THD *thd, bool in_log)
{
  wait_for_commit *own= thd->wait_for_commit_ptr;
  if (!own || !own->waitee.load(std::memory_order_acquire))
    return;
  if (in_log)
  {
    /* The server holds this from prepare_ordered() until it sets commit_started. It
       puts this one into the queue without a wait then. */
    mysql_mutex_lock(&LOCK_prepare_ordered);
    mysql_mutex_unlock(&LOCK_prepare_ordered);
    if (previous_is_queued(own))
      return;
  }
  /* The server would give this lock back meanwhile. A backup that gets it then waits
     for this transaction, see duckdb_start_consistent_snapshot(). */
  const auto backup_lock= thd->backup_commit_lock;
  thd->backup_commit_lock= nullptr;
  own->wait_for_prior_commit(thd, false);
  thd->backup_commit_lock= backup_lock;
}

/** The server applies the transaction again after all earlier ones */
static int repeat_applied(THD *thd)
{
  thd->mark_transaction_to_rollback(true);
  my_error(ER_LOCK_DEADLOCK, MYF(0));
  return HA_ERR_LOCK_DEADLOCK;
}

static void restart_later_applier(THD *thd, THD *later)
{
  thd_rpl_deadlock_check(thd, later);
}

static int commit_in_prepare(THD *thd, bool all)
{
  auto *ctx= get_duckdb_context(thd);
  /* MariaDB writes such a transaction past the queue of the binary log */
  static constexpr my_off_t LARGE= 1 << 20;
  my_off_t size= 0;
  if (mysql_bin_log.is_open() &&
      (thd->variables.option_bits & OPTION_BIN_LOG) &&
      flush_log_cache(thd, size))
    return 1;
  const myduck::TransactionKind kind{size > 0, has_other_engines(thd, all)};
  /* The binary log would find only after the COMMIT that the numbers do not grow */
  const bool is_strict= size && opt_gtid_strict_mode;
  if (wait_for_earlier_commits(thd, !is_strict, is_strict))
    return 1;
  /* The binary log would refuse the transaction after the COMMIT in DuckDB */
  if (is_strict && thd->variables.gtid_seq_no &&
      mysql_bin_log.check_strict_gtid_sequence(
          thd->variables.gtid_domain_id, thd->variables.server_id,
          thd->variables.gtid_seq_no, false))
    return 1;

  auto &con= ctx->get_connection();
  myduck::Dependencies dependencies;
  dependencies.keys= ctx->key_use();
  dependencies.deletes= dependencies.keys.frees;
  dependencies.frees_parents= myduck::frees_parents(*con.context);
  dependencies.keys.needs_parent= myduck::refers_to_parents(*con.context);
  dependencies.keys.frees|= dependencies.frees_parents;
  dependencies.rows= std::move(ctx->applied_rows());
  dependencies.seen= ctx->seen_ticket();
  const auto ticket=
      myduck::commit_order.begin(*con.context, std::move(dependencies));
  std::string error;
  bool failed;
  uint64_t log_number= 0;
  try
  {
    myduck::LogSync::Defer defer;
    myduck::mark_transaction(
        con, ticket, thd->transaction->implicit_xid.get_my_xid(), kind);
    failed= ctx->duckdb_trans_commit(error, true);
    log_number= defer.number();
  }
  catch (const std::exception &e)
  {
    failed= true;
    error= duckdb::ErrorData(e).Message();
  }
  myduck::commit_order.end(ticket, !failed);
  if (failed)
  {
    report_duckdb_error(thd, error, HA_ERR_GENERIC);
    return 1;
  }
  myduck::log_sync.wait(log_number);
  ctx->commit_ticket= ticket;
  ctx->commit_to_log= kind.in_log;
  ctx->commit_logged= false;
  myduck::commit_order.wait_for_turn(ticket, size > LARGE);
  wait_until_previous_cannot_fail(thd, kind.in_log);
  return 0;
}

#if MYSQL_VERSION_ID >= 110800
#define HTON_ARGUMENT
#else
#define HTON_ARGUMENT handlerton *,
#endif

static void duckdb_prepare_ordered(HTON_ARGUMENT THD *thd, bool)
{
  auto *ctx= get_duckdb_context(thd);
  if (ctx->commit_ticket && ctx->commit_to_log)
    myduck::commit_order.queued(ctx->commit_ticket);
}

static void duckdb_commit_ordered(HTON_ARGUMENT THD *thd, bool)
{
  auto *ctx= get_duckdb_context(thd);
  if (!ctx->commit_ticket)
    return;
  /* An error can close the binary log for good */
  if (ctx->commit_to_log && mysql_bin_log.is_open())
  {
    ctx->commit_logged= true;
    myduck::commit_order.decided(ctx->commit_ticket);
  }
  else
    /* Only now no later transaction can get to tc.log before this one */
    myduck::commit_order.queued(ctx->commit_ticket);
}

/** The second phase after commit_in_prepare() */
static void end_prepared_commit(THD *thd)
{
  auto *ctx= get_duckdb_context(thd);
  if (!ctx->commit_logged)
  {
    /* InnoDB answers before its COMMIT is on the disk */
    ha_flush_logs();
    myduck::commit_order.decided(ctx->commit_ticket);
    myduck::commit_order.store_decided(ctx->commit_ticket);
  }
  ctx->commit_ticket= 0;
}

/** DuckDB has committed a transaction that the others cannot commit */
static void fail_prepared_commit(THD *thd)
{
  static const char message[]=
      "DuckDB has committed the changes of a transaction that is rolled "
      "back in the binary log and in other engines";
  if (commit_error_action == COMMIT_ERROR_ABORT)
  {
    sql_print_error("DuckDB: %s: %s. The server stops now and rolls the "
                    "transaction back in DuckDB at the next start, see "
                    "duckdb_commit_error_action.",
                    message, thd->query());
    fflush(stderr);
    abort();
  }
  end_prepared_commit(thd);
  const std::string text= std::string(message) + ". Load these tables again: " +
                          get_duckdb_context(thd)->committed_tables();
  sql_print_error("DuckDB: %s: %s", text.c_str(), thd->query());
  push_warning(thd, Sql_condition::WARN_LEVEL_WARN,
               ER_WARNING_NOT_COMPLETE_ROLLBACK, text.c_str());
}

static void duckdb_commit_checkpoint_request(void *cookie)
{
  myduck::automatic_checkpoints.confirm_when_saved(cookie);
}

#if MYSQL_VERSION_ID >= 110800
static int duckdb_prepare(THD *thd, bool all)
#else
static int duckdb_prepare(handlerton *hton, THD *thd, bool all)
#endif
{
  if (all || !thd_test_options(thd, OPTION_NOT_AUTOCOMMIT | OPTION_BEGIN))
  {
    if (duckdb_transaction_invalid(thd))
      return HA_ERR_GENERIC;

    std::string error_msg;
    auto *ctx= get_duckdb_context(thd);
    if (ctx->flush_appenders(error_msg))
    {
      report_duckdb_error(thd, error_msg, HA_DUCKDB_APPEND_ERROR);
      return 1;
    }
    if (commits_in_prepare(thd))
      return commit_in_prepare(thd, all);
  }
  return 0;
}

/* ----- SAVEPOINT ----- */

static int savepoint_error(THD *thd, const std::string &error)
{
  report_duckdb_error(thd, error, HA_DUCKDB_DML_ERROR);
  return 1;
}

#if MYSQL_VERSION_ID >= 110800
static int duckdb_savepoint_set(THD *thd, void *savepoint)
#else
static int duckdb_savepoint_set(handlerton *, THD *thd, void *savepoint)
#endif
{
  auto *ctx= get_duckdb_context(thd);
  std::string error;
  if (!thd->in_sub_stmt)
    ctx->forget_statement_savepoint();
  /* In a stored function the statement around it can still fail as a whole */
  if ((thd->in_sub_stmt && ctx->begin_undoable_statement(error)) ||
      (ctx->has_buffered_rows() && ctx->flush_appenders(error)))
    return savepoint_error(thd, error);
  *static_cast<unsigned *>(savepoint)= ctx->savepoints().set();
  return 0;
}

#if MYSQL_VERSION_ID >= 110800
static int duckdb_savepoint_rollback(THD *thd, void *savepoint)
#else
static int duckdb_savepoint_rollback(handlerton *, THD *thd, void *savepoint)
#endif
{
  std::string error;
  if (get_duckdb_context(thd)->rollback_to_savepoint(
          *static_cast<unsigned *>(savepoint), error))
    return savepoint_error(thd, error);
  return 0;
}

#if MYSQL_VERSION_ID >= 110800
static int duckdb_savepoint_release(THD *thd, void *savepoint)
#else
static int duckdb_savepoint_release(handlerton *, THD *thd, void *savepoint)
#endif
{
  auto *ctx= get_duckdb_context(thd);
  std::string error;
  if (ctx->has_buffered_rows() && ctx->flush_appenders(error))
    return savepoint_error(thd, error);
  ctx->savepoints().release(*static_cast<unsigned *>(savepoint));
  return 0;
}

static void push_duckdb_query_error(const std::string &err)
{
  if (err.find("Parser Error") != std::string::npos ||
      err.find("syntax error") != std::string::npos)
  {
    my_printf_error(ER_PARSE_ERROR, "%s", MYF(0), err.c_str());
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
  if (commit_trx ||
      (!thd_test_options(thd, OPTION_NOT_AUTOCOMMIT | OPTION_BEGIN)))
  {
    srv_duckdb_status.duckdb_commit++;

    std::string error_msg;
    auto *ctx= get_duckdb_context(thd);
    if (ctx->commit_ticket)
    {
      end_prepared_commit(thd);
      end_ddl_unless_undoable(thd);
      return 0;
    }

    /* The single-engine path has no prepare, see duckdb_transaction_invalid */
    if (duckdb_transaction_invalid(thd))
    {
      {
        std::string rb_msg;
        if (ctx->duckdb_trans_rollback(rb_msg))
          sql_print_warning("DuckDB: rollback after a failed commit failed: %s",
                            rb_msg.c_str());
      }
      return HA_ERR_GENERIC;
    }

    /* Safety net: flush if prepare() was not called (no 2PC).
       This is a no-op when appenders were already flushed. */
    if (ctx->flush_appenders(error_msg))
    {
      report_duckdb_error(thd, error_msg, HA_DUCKDB_APPEND_ERROR);
      ctx->duckdb_trans_rollback(error_msg);
      return 1;
    }

    if (commit_ddl(thd, error_msg))
    {
      if (has_other_engines(thd, commit_trx))
      {
        static const char message[]=
            "the other engines and the binary log have committed the transaction "
            "without DuckDB, because it uses a table of an engine without "
            "two-phase commit, such as Aria";
        sql_print_error("DuckDB: %s: %s", message, error_msg.c_str());
        push_warning(thd, Sql_condition::WARN_LEVEL_WARN,
                     ER_WARNING_NOT_COMPLETE_ROLLBACK, message);
      }
      report_duckdb_error(thd, error_msg, HA_ERR_GENERIC);
      ctx->duckdb_trans_rollback(error_msg);
      return 1;
    }
    end_ddl_unless_undoable(thd);
  }
  else
  {
    auto *ctx= get_duckdb_context(thd);
    std::string error;
    if (ctx->end_undoable_statement(error))
    {
      report_duckdb_error(thd, error, HA_DUCKDB_APPEND_ERROR);
      undo_statement(thd);
      return 1;
    }
    ctx->end_statement(
        thd->ha_data[duckdb_hton->slot].ha_info[0].is_trx_read_write());
  }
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
    if (ctx->commit_ticket)
      fail_prepared_commit(thd);
    if (ctx->duckdb_trans_rollback(error_msg))
    {
      my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC, error_msg.c_str(), "DuckDB");
      return 1;
    }
    end_ddl_unless_undoable(thd);
  }
  else
    return undo_statement(thd);
  return 0;
}

/*
  DDL of other sessions may go on with the tables that were only read since the
  savepoint. DuckDB would refuse it for one that this transaction has changed,
  although ROLLBACK TO has put its rows back.
*/
static bool duckdb_savepoint_can_release_mdl(HTON_ARGUMENT THD *thd)
{
  auto *ctx= get_duckdb_context(thd);
  return !ctx->has_buffered_rows() &&
         !(ctx->has_transaction() && ctx->changes_data());
}

/* XAER_NOTA ("unknown XID") of the X/Open XA spec; the server headers
   do not define it. */
static constexpr int DUCKDB_XAER_NOTA= -4;

/**
  The binary log knows nothing of some transactions, e.g. those of a target without
  log_slave_updates. Other engines have prepared them before DuckDB committed. If
  none of them says so any more, they have committed too.
*/
static void commit_as_other_engines(myduck::CommitRecovery &recovery)
{
  static constexpr uint MOST= 65536;
  std::set<uint64_t> prepared;
  const auto undecided= recovery.undecided();
  if (std::none_of(undecided.begin(), undecided.end(),
                   [&](const auto &transaction) {
                     return !transaction.kind.in_log;
                   }))
    return;
  std::vector<XID> list(MOST);
  for (uint i= 0; i < MAX_HA; i++)
  {
    const st_plugin_int *plugin= hton2plugin[i];
    if (!plugin || plugin->state != PLUGIN_IS_READY ||
        plugin->data == duckdb_hton)
      continue;
#if MYSQL_VERSION_ID >= 110800
    auto *engine= static_cast<transaction_participant *>(plugin->data);
    const auto recover= [&] { return engine->recover(list.data(), MOST); };
#else
    auto *engine= static_cast<handlerton *>(plugin->data);
    const auto recover= [&] {
      return engine->recover(engine, list.data(), MOST);
    };
#endif
    if (!engine->recover)
      continue;
    for (int found= MOST; found == (int) MOST;)
    {
      found= recover();
      for (int j= 0; j < found; j++)
        prepared.insert(list[j].get_my_xid());
    }
  }
  for (const auto &transaction : undecided)
    if (!transaction.kind.in_log && transaction.kind.has_others &&
        !prepared.count(transaction.xid))
      recovery.decide(transaction.xid, true);
}

/*
  Recovery after a crash, see CommitRecovery: the server asks for transactions
  that DuckDB has committed in prepare() and that may be missing in the binary
  log, and decides about them. DuckDB does not open its database before that.
  Explicit XA is refused (reject_xa_if_active()).
*/
static int duckdb_recover(HTON_ARGUMENT XID *list, uint length)
{
  auto *recovery= myduck::DuckdbManager::Recovery();
  if (!recovery || myduck::DuckdbManager::IsInitialized())
    return 0;
  const auto xids= recovery->undecided();
  if (xids.empty())
  {
    if (open_duckdb_after_recovery())
      unireg_abort(1);
    return 0;
  }
  /* The server may decide about each part of the list or about all at the end */
  static uint64_t last= 0;
  uint found= 0;
  for (size_t i= 0; i < xids.size() && found < length; i++)
    if (xids[i].ticket > last)
    {
      list[found++].set(xids[i].xid);
      last= xids[i].ticket;
    }
  if (found < length)
    last= 0;
  return found;
}

static int duckdb_commit_by_xid(HTON_ARGUMENT XID *xid)
{
  auto *recovery= myduck::DuckdbManager::Recovery();
  return recovery && recovery->decide(xid->get_my_xid(), true)
             ? 0 : DUCKDB_XAER_NOTA;
}

static int duckdb_rollback_by_xid(HTON_ARGUMENT XID *xid)
{
  auto *recovery= myduck::DuckdbManager::Recovery();
  return recovery && recovery->decide(xid->get_my_xid(), false)
             ? 0 : DUCKDB_XAER_NOTA;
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
    if (!ctx->ddl_statement().logs.empty())
      end_ddl_statement(thd);
    /* Unpublish first: duckdb_kill_query() reads it under LOCK_thd_data. */
    thd_set_ha_data(thd, duckdb_hton, nullptr);
    delete ctx;
  }
  return 0;
}

void myduck::apply_global_setting(const std::function<std::string()> &setting)
{
  static std::mutex one_at_a_time;
  mysql_mutex_unlock(&LOCK_global_system_variables);
  try
  {
    std::lock_guard<std::mutex> guard(one_at_a_time);
    myduck::duckdb_query(setting());
  }
  catch (...)
  {
  }
  mysql_mutex_lock(&LOCK_global_system_variables);
}

void myduck::kill_background_reader(THD *reader)
{
  reader->awake(KILL_QUERY);
  /* awake() spares system threads that wait for a table lock */
  mysql_mutex_lock(&reader->LOCK_thd_kill);
  reader->abort_current_cond_wait(true);
  mysql_mutex_unlock(&reader->LOCK_thd_kill);
}

static void duckdb_kill_query(handlerton *, THD *thd, enum thd_kill_levels)
{
  auto *ctx= static_cast<myduck::DuckdbThdContext *>(
      thd_get_ha_data(thd, duckdb_hton));
  if (ctx)
    ctx->interrupt();
}

/* Ha_trx_info::m_next is private: an explicit instantiation of a template may
   name it */
template <class Tag, typename Tag::type Member>
struct RevealMember
{
  friend typename Tag::type member(Tag) { return Member; }
};
struct NextEngine
{
  using type= Ha_trx_info *Ha_trx_info::*;
  friend type member(NextEngine);
};
template struct RevealMember<NextEngine, &Ha_trx_info::m_next>;

/**
  Let DuckDB be the last engine that prepares and commits the transaction. New
  engines come to the front of the list.
*/
static void move_to_end(THD_TRANS &trans)
{
  const auto next= member(NextEngine());
  Ha_trx_info *info= trans.ha_list;
  if (!info || info->ht() != duckdb_hton || !info->next())
    return;
  trans.ha_list= info->next();
  Ha_trx_info *last= trans.ha_list;
  while (last->next())
    last= last->next();
  last->*next= info;
  info->*next= nullptr;
}

static void register_with_server(THD *thd)
{
  trans_register_ha(thd, false, duckdb_hton, 0);
  move_to_end(thd->transaction->stmt);

  if (thd_test_options(thd, OPTION_NOT_AUTOCOMMIT | OPTION_BEGIN))
  {
    /* The server asks for these savepoints, too, because of move_to_end() */
    if (!thd->ha_data[duckdb_hton->slot].ha_info[1].is_started())
      for (auto *savepoint= thd->transaction->savepoints; savepoint;
           savepoint= savepoint->prev)
        *reinterpret_cast<unsigned *>(reinterpret_cast<uchar *>(savepoint) +
                                      duckdb_hton->savepoint_offset)= 0;
    trans_register_ha(thd, true, duckdb_hton, 0);
    move_to_end(thd->transaction->all);
  }
}

/**
  Let a parallel applier see all earlier transactions of the source, for a change that
  ParallelApply cannot watch.
*/
static int see_earlier_transactions(THD *thd)
{
  auto *ctx= get_duckdb_context(thd);
  if (!ctx->applies_in_parallel() || ctx->sees_earlier())
    return 0;
  if (ctx->has_applied_rows())
    return repeat_applied(thd);
  if (wait_for_earlier_commits(thd, false, false))
    return HA_ERR_GENERIC;
  std::string error;
  if (ctx->renew_snapshot(error))
  {
    report_duckdb_error(thd, error, HA_ERR_GENERIC);
    return HA_ERR_GENERIC;
  }
  ctx->set_sees_earlier();
  return 0;
}

/**
  Later transactions can have changed the same rows already, after a conflict in
  DuckDB or if this one does not claim its rows. They must start again before the
  COMMIT of this one begins: the server may let others run then that rely on them.
*/
static int restart_later_appliers(THD *thd)
{
  auto *ctx= get_duckdb_context(thd);
  for (;;)
  {
    ApplierWait wait(thd, 0);
    if (!myduck::parallel_apply.restart_later(
            ctx, [thd](THD *later) { restart_later_applier(thd, later); }))
      return 0;
    wait.wait(false);
    if (thd->killed)
    {
      thd->send_kill_message();
      return HA_ERR_ABORTED_BY_USER;
    }
  }
}

/** Without that an applier cannot repeat a transaction whose COMMIT has begun */
static bool can_undo_position()
{
  using Participant= std::remove_pointer_t<decltype(
      std::declval<const Ha_trx_info>().ht())>;
  auto *table= rpl_global_gtid_slave_state->gtid_pos_tables.load(
      std::memory_order_acquire);
  for (; table; table= table->next)
  {
    const auto *engine= static_cast<const Participant *>(table->table_hton);
    if (!engine || !engine->commit || engine->flags & HTON_NO_ROLLBACK)
      return false;
  }
  return true;
}

static int duckdb_register_trx(THD *thd)
{
  auto *ctx= get_duckdb_context(thd);
  const bool is_first= !ctx->has_transaction();
  if (is_first)
  {
    myduck::let_checkpoint_go_first();
    ctx->set_began_in_program(thd->spcont && !thd->transaction->all.ha_list);
  }
  if (!thd->in_sub_stmt)
    ctx->set_has_savepoint(thd->transaction->savepoints);
  std::string error_msg;
  if (ctx->duckdb_trans_begin(error_msg))
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC, error_msg.c_str(),
             "DuckDB");
    return HA_ERR_GENERIC;
  }

  register_with_server(thd);
  if (!ctx->applies_in_parallel())
    return 0;
  const bool claims_rows= myduck::thd_is_row_injection(thd);
  if (!claims_rows || !can_undo_position())
    if (int error= see_earlier_transactions(thd))
      return error;
  if (claims_rows ? is_first && ctx->had_conflict() : !ctx->restarted_later())
    if (int error= restart_later_appliers(thd))
      return error;
  if (!claims_rows)
    ctx->set_restarted_later();
  return 0;
}

#if MYSQL_VERSION_ID >= 110800
using Participant= transaction_participant;
#else
using Participant= handlerton;
#endif

static std::vector<Participant *> engines_of_transaction(const THD *thd)
{
  std::vector<Participant *> engines;
  for (auto *info= thd->transaction->all.ha_list; info; info= info->next())
    engines.push_back(info->ht());
  return engines;
}

/** Let the engines that have started before DuckDB start again */
static bool restart_snapshots(THD *thd, const std::vector<Participant *> &engines)
{
  for (auto *engine : engines)
#if MYSQL_VERSION_ID >= 110800
    if (engine->start_consistent_snapshot &&
        engine->start_consistent_snapshot(thd))
#else
    if (engine->start_consistent_snapshot &&
        engine->start_consistent_snapshot(engine, thd))
#endif
      return true;
  return false;
}

/**
  START TRANSACTION WITH CONSISTENT SNAPSHOT. The server holds
  LOCK_commit_ordered, so that no transaction commits in the binary log and in
  other engines meanwhile. But DuckDB can have some already that wait for this
  lock. They must go on first, and the snapshots of other engines be renewed.
*/
static int duckdb_start_consistent_snapshot(HTON_ARGUMENT THD *thd)
{
#if MYSQL_VERSION_ID >= 120300
  const bool other_log= opt_binlog_engine_hton || WSREP(thd);
#else
  const bool other_log= WSREP(thd);
#endif
  if (other_log)
    push_warning(thd, Sql_condition::WARN_LEVEL_WARN, ER_UNKNOWN_ERROR,
                 "DuckDB: with --binlog-storage-engine or Galera the snapshot can "
                 "lack transactions in DuckDB that other engines have");
  auto &order= myduck::commit_order;
  struct Closed
  {
    ~Closed() { myduck::commit_order.open(); }
  } closed;
  if (!order.close())
  {
    mysql_mutex_unlock(&LOCK_commit_ordered);
    bool failed= false;
    while (!order.wait_until_decided(std::chrono::milliseconds(100)))
      if (thd->killed)
      {
        thd->send_kill_message();
        failed= true;
        break;
      }
    const auto engines= engines_of_transaction(thd);
    failed|= ha_rollback_trans(thd, false) || ha_rollback_trans(thd, true);
    mysql_mutex_lock(&LOCK_commit_ordered);
    if (failed || restart_snapshots(thd, engines))
      return 1;
  }

  auto *ctx= get_duckdb_context(thd);
  std::string error;
  if (ctx->duckdb_trans_begin(error))
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC, error.c_str(), "DuckDB");
    return 1;
  }
  register_with_server(thd);
  try
  {
    myduck::fix_snapshot(ctx->get_connection());
    /* So that a warning says if a failed query loses it */
    ctx->end_statement(false);
  }
  catch (const std::exception &e)
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC,
             duckdb::ErrorData(e).Message().c_str(), "DuckDB");
    return 1;
  }
  return 0;
}

static int register_table(THD *thd, const TABLE *table, bool writes)
{
  auto *ctx= get_duckdb_context(thd);
  const bool may_be_old=
      ctx->has_transaction() && !ctx->duckdb_trans_invalidated();
  if (int ret= duckdb_register_trx(thd))
    return ret;
  if (may_be_old && ctx->has_unchanged_table(table->s->table_map_id, writes) &&
      myduck::replaced_tables() == ctx->replaced_before())
    return 0;
  if (writes)
    ctx->note_written_table(std::string(table->s->db.str, table->s->db.length) +
                            "." +
                            std::string(table->s->table_name.str,
                                        table->s->table_name.length));
  if (!may_be_old || table->s->tmp_table != NO_TMP_TABLE)
    return 0;
  const std::string db(table->s->db.str, table->s->db.length);
  const std::string name(table->s->table_name.str, table->s->table_name.length);
  if (ctx->has_unchanged_table(table->s->table_map_id, writes) &&
      !myduck::replaced_since(db, name, ctx->replaced_before()))
    return 0;
  if (!myduck::has_snapshot(ctx->get_connection()))
  {
    ctx->snapshot_begins();
    return 0;
  }
  try
  {
    if (!myduck::changed_by_others(ctx->get_connection(), db, name, writes,
                                   ctx->replaced_before()))
    {
      ctx->note_unchanged_table(table->s->table_map_id, writes);
      return 0;
    }
    report_duckdb_error(thd,
                        "TransactionContext Error: Conflict on table \"" + db +
                            "." + name +
                            "\": another transaction has changed it");
  }
  catch (const std::exception &e)
  {
    report_duckdb_error(thd, duckdb::ErrorData(e).Message());
  }
  return HA_ERR_GENERIC;
}

/*
  The tables of a DROP DATABASE that delete_table() could not drop because
  DuckDB refuses to drop a parent before its child. duckdb_drop_database()
  drops them once their children are gone. Valid for the statement that made
  the list (query_id) only.
*/
static thread_local struct DeferredDrops
{
  THD *thd= nullptr;
  query_id_t query_id= 0;
  std::vector<std::pair<std::string, std::string>> tables;
} deferred_drops;

static void restore_deferred_drops(THD *thd, const std::string &db)
{
  deferred_drops= {thd, thd->query_id, {}};
  auto con= myduck::DuckdbManager::CreateConnection();
  if (!con)
    return;
  try
  {
    for (const auto &log_table : myduck::change_log_tables(*con))
      for (const auto &drop : myduck::change_log_unfinished_drops(*con,
                                                                  log_table))
        if (drop.db == db && !myduck::table_in_server(drop.db, drop.from) &&
            myduck::find_in_catalog(*con, drop.db, drop.from).exact)
          deferred_drops.tables.emplace_back(drop.db, drop.from);
  }
  catch (const std::exception &e)
  {
    sql_print_error("DuckDB: reading the change log failed: %s", e.what());
  }
}

/*
  Drop the AUTO_INCREMENT sequence of a table, if any. It must go after the
  table: while the column default exists the catalog dependency blocks the
  drop. RENAME TABLE leaves the sequence under its old name, so the caller
  looks it up before it drops the table.
*/
static bool find_table_sequence(duckdb::Connection &con, const std::string &db,
                                const std::string &table,
                                std::string &sequence, std::string &error)
{
  try
  {
    sequence= myduck::find_autoinc_sequence(con, db, table);
    return false;
  }
  catch (const std::exception &e)
  {
    error= duckdb::ErrorData(e).Message();
  }
  catch (...)
  {
    error= "unknown exception";
  }
  return true;
}

static bool drop_table_sequence(duckdb::Connection &con, const std::string &db,
                                const std::string &table,
                                const std::string &sequence,
                                std::string &error)
{
  try
  {
    std::string query=
        myduck::drop_autoinc_sequences_query(con, db, table, sequence);
    if (query.empty())
      return false;
    auto res= myduck::duckdb_query(con, query);
    if (!res->HasError())
      return false;
    error= res->GetError();
  }
  catch (const std::exception &e)
  {
    error= duckdb::ErrorData(e).Message();
  }
  catch (...)
  {
    error= "unknown exception";
  }
  return true;
}

static bool duckdb_fk_count(THD *thd, const std::string &db,
                            const std::string &table, bool as_child,
                            const std::vector<std::pair<std::string,
                                                        std::string>>
                                &children_excluded,
                            int64_t *count);

static void drop_database_in_duckdb(THD *thd, const char *path)
{
  DBUG_ENTER("drop_database_in_duckdb");

  Databasename db(path);

  if (duckdb_register_trx(thd))
    DBUG_VOID_RETURN;
  auto *ctx= get_duckdb_context(thd);

  /*
    Only the tables that the server asked to drop are dropped: a plain DROP
    SCHEMA below must not take with it what is not ours, such as the tables
    of a database whose name differs only in case (DuckDB compares schema
    names without case), or DuckDB-only tables made by run_in_duckdb().
  */
  if (deferred_drops.thd == thd && deferred_drops.query_id == thd->query_id)
  {
    std::vector<std::string> pending;
    for (const auto &t : deferred_drops.tables)
      if (t.first == db.name)
        pending.push_back(t.second);

    /*
      A table can be refused again while a table that references it is still
      there, and the server visits the tables in an order we do not control.
      Repeat until a pass drops nothing: every pass drops at least the tables
      whose children are gone, so a chain of any depth goes in as many passes
      as it is deep.
    */
    std::string last_error;
    bool progress= true;
    while (progress && !pending.empty())
    {
      progress= false;
      for (auto it= pending.begin(); it != pending.end();)
      {
        /*
          Do not send a DROP that DuckDB refuses: the refusal aborts the
          transaction and every later statement fails. A table that a child
          still references waits for a later pass; if the count itself
          fails, the DROP reports what it finds.
        */
        int64_t referenced= 0;
        if (!duckdb_fk_count(thd, db.name, *it, false, {}, &referenced) &&
            referenced > 0)
        {
          last_error= "it is referenced by a FOREIGN KEY";
          ++it;
          continue;
        }
        std::string sequence, seq_error;
        if (find_table_sequence(ctx->get_connection(), db.name, *it, sequence,
                                seq_error))
        {
          last_error= seq_error;
          ++it;
          continue;
        }
        auto res= myduck::duckdb_query(
            ctx->get_connection(),
            "DROP TABLE IF EXISTS " + quote_duckdb_identifier(db.name) + "." +
                quote_duckdb_identifier(*it));
        if (res->HasError())
        {
          last_error= res->GetError();
          ++it;
          continue;
        }
        if (drop_table_sequence(ctx->get_connection(), db.name, *it, sequence,
                                seq_error))
          sql_print_warning("DuckDB: DROP SEQUENCE of '%s.%s' failed: %s",
                            db.name.c_str(), it->c_str(), seq_error.c_str());
        it= pending.erase(it);
        progress= true;
      }
    }
    for (const auto &t : pending)
    {
      sql_print_warning("DuckDB: DROP TABLE of '%s.%s' failed: %s",
                        db.name.c_str(), t.c_str(), last_error.c_str());
      push_warning_printf(thd, Sql_condition::WARN_LEVEL_WARN,
                          ER_UNKNOWN_ERROR,
                          "DuckDB: dropping table '%s.%s' failed, it "
                          "remains in DuckDB: %s",
                          db.name.c_str(), t.c_str(), last_error.c_str());
    }
  }
  deferred_drops= {};

  /*
    DuckDB refuses to drop a schema that still has objects, and that error
    aborts the transaction: its COMMIT then becomes a silent ROLLBACK that
    undoes the drops above, while the server has removed the .frm files and
    reports success. So look first, and drop the schema only when it is
    empty. What can remain: an object made by run_in_duckdb() (a table,
    view, sequence, macro or type), a table that could not be dropped, or
    the tables of a database whose name differs only in case (DuckDB
    compares schema names without case).
  */
  std::string schema_lit= "'";
  for (char c : db.name)
  {
    if (c == '\'')
      schema_lit+= '\'';
    schema_lit+= c;
  }
  schema_lit+= "'";
  auto left= myduck::duckdb_query(
      ctx->get_connection(),
      "SELECT DISTINCT name FROM ("
      "SELECT table_name AS name, schema_name, database_name "
      "FROM duckdb_tables() UNION ALL "
      "SELECT view_name, schema_name, database_name FROM duckdb_views() "
      "WHERE NOT internal UNION ALL "
      "SELECT sequence_name, schema_name, database_name "
      "FROM duckdb_sequences() UNION ALL "
      "SELECT function_name, schema_name, database_name "
      "FROM duckdb_functions() WHERE NOT internal UNION ALL "
      "SELECT type_name, schema_name, database_name "
      "FROM duckdb_types() WHERE NOT internal) "
      "WHERE database_name = current_database() AND "
      "lower(schema_name)=lower(" + schema_lit + ") ORDER BY name");
  std::string remaining;
  size_t remaining_count= 0;
  if (left->HasError())
  {
    sql_print_warning("DuckDB: listing the objects of schema '%s' failed: %s",
                      db.name.c_str(), left->GetError().c_str());
    push_warning_printf(thd, Sql_condition::WARN_LEVEL_WARN, ER_UNKNOWN_ERROR,
                        "DuckDB: schema '%s' is not dropped, listing its "
                        "objects failed: %s",
                        db.name.c_str(), left->GetError().c_str());
    DBUG_VOID_RETURN;
  }
  try
  {
    for (auto chunk= left->Fetch(); chunk && chunk->size(); chunk= left->Fetch())
    {
      for (size_t i= 0; i < chunk->size(); i++, remaining_count++)
      {
        if (remaining_count < 5)
          remaining+= (remaining.empty() ? "" : ", ") +
                      chunk->GetValue(0, i).ToString();
      }
    }
  }
  catch (const std::exception &e)
  {
    sql_print_warning("DuckDB: listing the objects of schema '%s' failed: %s",
                      db.name.c_str(), e.what());
    push_warning_printf(thd, Sql_condition::WARN_LEVEL_WARN, ER_UNKNOWN_ERROR,
                        "DuckDB: schema '%s' is not dropped, listing its "
                        "objects failed: %s",
                        db.name.c_str(), e.what());
    DBUG_VOID_RETURN;
  }
  catch (...)
  {
    sql_print_warning("DuckDB: listing the objects of schema '%s' failed: "
                      "unknown exception",
                      db.name.c_str());
    push_warning_printf(thd, Sql_condition::WARN_LEVEL_WARN, ER_UNKNOWN_ERROR,
                        "DuckDB: schema '%s' is not dropped, listing its "
                        "objects failed: unknown exception",
                        db.name.c_str());
    DBUG_VOID_RETURN;
  }
  if (remaining_count)
  {
    if (remaining_count > 5)
      remaining+= ", ...";
    sql_print_warning("DuckDB: schema '%s' is not dropped, it still has: %s",
                      db.name.c_str(), remaining.c_str());
    push_warning_printf(thd, Sql_condition::WARN_LEVEL_WARN, ER_UNKNOWN_ERROR,
                        "DuckDB: schema '%s' is not dropped, it still has: %s",
                        db.name.c_str(), remaining.c_str());
    DBUG_VOID_RETURN;
  }

  std::string query= "DROP SCHEMA IF EXISTS " + quote_duckdb_identifier(db.name);
  auto query_result= myduck::duckdb_query(ctx->get_connection(), query);
  if (query_result->HasError())
  {
    /* This hook returns void, so tell the client with a warning. */
    sql_print_warning("DuckDB: %s failed: %s", query.c_str(),
                      query_result->GetError().c_str());
    push_warning_printf(thd, Sql_condition::WARN_LEVEL_WARN, ER_UNKNOWN_ERROR,
                        "DuckDB: dropping schema '%s' failed: %s",
                        db.name.c_str(), query_result->GetError().c_str());
  }
  DBUG_VOID_RETURN;
}

static void duckdb_drop_database(handlerton *, char *path)
{
  THD *thd= current_thd;
  DBUG_ENTER("duckdb_drop_database");
  const bool own_transaction= !get_duckdb_context(thd)->has_transaction();
  restore_deferred_drops(thd, Databasename(path).name);
  drop_database_in_duckdb(thd, path);
  if (own_transaction)
    finish_own_transaction(thd, 0);
  DBUG_VOID_RETURN;
}

/* ----- Handlerton init ----- */

static void duckdb_opened()
{
  quack_init(duckdb_hton);
  sql_print_information("DuckDB storage engine initialized");
}

static bool open_duckdb_after_recovery()
{
  if (myduck::DuckdbManager::FinishRecovery())
    return true;
  duckdb_opened();
  return false;
}

static int duckdb_init_func(void *p)
{
  DBUG_ENTER("duckdb_init_func");

  if (duckdb_plugin_api_init())
    DBUG_RETURN(1);

  duckdb_hton= (handlerton *) p;
  duckdb_hton->db_type= DB_TYPE_AUTOASSIGN;
  duckdb_hton->create= duckdb_create_handler;
  duckdb_hton->flags= HTON_TEMPORARY_NOT_SUPPORTED | HTON_NO_PARTITION;
#ifdef HTON_REQUIRES_RPL_GROUP_COMMIT_BARRIER
  duckdb_hton->flags|= HTON_REQUIRES_RPL_GROUP_COMMIT_BARRIER;
#endif
  duckdb_hton->prepare= duckdb_prepare;
  duckdb_hton->commit= duckdb_commit;
  duckdb_hton->rollback= duckdb_rollback;
  duckdb_hton->savepoint_offset= sizeof(unsigned);
  duckdb_hton->savepoint_set= duckdb_savepoint_set;
  duckdb_hton->savepoint_rollback= duckdb_savepoint_rollback;
  duckdb_hton->savepoint_release= duckdb_savepoint_release;
  duckdb_hton->recover= duckdb_recover;
  duckdb_hton->commit_by_xid= duckdb_commit_by_xid;
  duckdb_hton->rollback_by_xid= duckdb_rollback_by_xid;
  duckdb_hton->prepare_ordered= duckdb_prepare_ordered;
  duckdb_hton->commit_ordered= duckdb_commit_ordered;
  duckdb_hton->commit_checkpoint_request= duckdb_commit_checkpoint_request;
  duckdb_hton->savepoint_rollback_can_release_mdl=
      duckdb_savepoint_can_release_mdl;
  duckdb_hton->start_consistent_snapshot= duckdb_start_consistent_snapshot;
  duckdb_hton->close_connection= duckdb_close_connection;
  duckdb_hton->kill_query= duckdb_kill_query;
  duckdb_hton->drop_database= duckdb_drop_database;
#if MYSQL_VERSION_ID >= 110800
  /* With --binlog-storage-engine recover() is called only once */
  duckdb_hton->signal_tc_log_recovery_done= [] {
    if (!myduck::DuckdbManager::IsInitialized() && open_duckdb_after_recovery())
      unireg_abort(1);
  };
#endif
  duckdb_hton->signal_ddl_recovery_done= duckdb_ddl_recovery_done;
  duckdb_hton->check_version= duckdb_check_version;

  duckdb_hton->create_select= create_duckdb_select_handler;
  duckdb_hton->create_unit= create_duckdb_unit_handler;

  if (myduck::DuckdbManager::CreateInstance())
  {
    sql_print_error("DuckDB: failed to create DuckdbManager instance");
    DBUG_RETURN(1);
  }

  if (myduck::DuckdbManager::IsInitialized())
    duckdb_opened();
  else
    /* Before the server rolls back in the other engines */
    commit_as_other_engines(*myduck::DuckdbManager::Recovery());
  DBUG_RETURN(0);
}

static int duckdb_deinit_func(void *p)
{
  DBUG_ENTER("duckdb_deinit_func");
  duckdb_stop_cdc();
  quack_stop();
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

struct ha_duckdb::NativeScan
{
  duckdb::shared_ptr<duckdb::DataTable> storage;
  duckdb::TableFilterSet filters;
  duckdb::TableScanState cursor;
  std::vector<Field *> fields;
  /** Row ids of all rows that can match, in order; used if filtered is set */
  std::vector<int64_t> row_ids;
  bool filtered= false;
  /** An ORDER BY for the rows, or empty */
  std::string order;
  /** If the rows are few, how many to read by row id at a time; else 0 */
  size_t rows_at_a_time= 0;
  size_t rows_read= 0;
  duckdb::unique_ptr<duckdb::QueryResult> matches;
};

/* The row that kept the last row of INSERT IGNORE, REPLACE or the like out */
struct ha_duckdb::DuplicateRow
{
  uint key;
  std::vector<Field *> fields;
  duckdb::unique_ptr<duckdb::DataChunk> row;
  std::vector<String> blobs;
};

struct ha_duckdb::SavedRows
{
  SavedRows(duckdb::ClientContext &context,
            const duckdb::vector<duckdb::LogicalType> &types)
      : rows(duckdb::BufferManager::GetBufferManager(context), types)
  {
  }

  std::vector<Field *> fields;
  duckdb::ColumnDataCollection rows;
  struct LoadedChunk
  {
    duckdb::DataChunk rows;
    duckdb::idx_t index= duckdb::DConstants::INVALID_INDEX;
  };
  std::array<LoadedChunk, 256> loaded;
  duckdb::shared_ptr<duckdb::RowGroupSegmentTree> tree;
  std::unordered_map<int64_t, duckdb::idx_t> places;
};

ha_duckdb::ha_duckdb(handlerton *hton, TABLE_SHARE *table_arg)
    : handler(hton, table_arg)
{
  my_bitmap_init(&m_blob_map, nullptr, MAX_FIELDS);
}

ha_duckdb::~ha_duckdb() { my_bitmap_free(&m_blob_map); }

/* ----- Basic handler methods ----- */

/* A DECIMAL column that is a DOUBLE in DuckDB, because the table is old */
static void warn_about_doubles(const TABLE *table)
{
  static std::mutex mutex;
  static std::set<std::string> known;
  if (myduck::use_double_for_decimal || table->s->tmp_table ||
      std::none_of(table->field, table->field + table->s->fields,
                   is_long_decimal))
    return;
  const std::string schema(table->s->db.str, table->s->db.length),
      name(table->s->table_name.str, table->s->table_name.length);
  std::lock_guard<std::mutex> guard(mutex);
  if (!known.insert(schema + "." + name).second)
    return;
  try
  {
    auto connection= myduck::DuckdbManager::CreateConnection();
    for (Field **field= table->field; connection && *field; field++)
    {
      if (!is_long_decimal(*field))
        continue;
      const std::string column((*field)->field_name.str,
                               (*field)->field_name.length);
      auto found= connection->Query(
          "SELECT 1 FROM duckdb_columns() WHERE schema_name = " +
          duckdb::SQLString::ToString(schema) + " AND table_name = " +
          duckdb::SQLString::ToString(name) + " AND column_name = " +
          duckdb::SQLString::ToString(column) + " AND data_type = 'DOUBLE'");
      if (!found->HasError() && found->RowCount())
        sql_print_warning(
            "DuckDB: DECIMAL column `%s`.`%s`.`%s` has more than 38 digits and "
            "keeps about 15 of them. ALTER TABLE ... FORCE stores all digits "
            "of new values",
            schema.c_str(), name.c_str(), column.c_str());
    }
  }
  catch (const std::exception &)
  {
    /* Only a warning */
  }
}

/* Older tables have DOUBLE for a DECIMAL with more than 38 digits */
bool has_exact_decimals(const TABLE *table)
{
  auto *share= static_cast<Duckdb_share *>(table->s->ha_share);
  if (share && share->has_exact_decimals.load())
    return true;
  std::set<std::string> wide;
  for (Field **field= table->field; *field; field++)
    if (is_long_decimal(*field) && !is_decimal_text(*field))
      wide.insert(duckdb::StringUtil::Lower((*field)->field_name.str));
  try
  {
    auto connection= myduck::DuckdbManager::CreateConnection();
    auto types= connection->Query(
        "SELECT column_name FROM duckdb_columns() WHERE schema_name = " +
        duckdb::SQLString::ToString(
            std::string(table->s->db.str, table->s->db.length)) +
        " AND table_name = " +
        duckdb::SQLString::ToString(std::string(
            table->s->table_name.str, table->s->table_name.length)) +
        " AND starts_with(data_type, 'DECIMAL')");
    if (types->HasError())
      return false;
    while (const auto chunk= types->Fetch())
      for (duckdb::idx_t row= 0; row < chunk->size(); row++)
        wide.erase(
            duckdb::StringUtil::Lower(chunk->GetValue(0, row).ToString()));
  }
  catch (const std::exception &)
  {
    return false;
  }
  if (wide.empty() && share)
    share->has_exact_decimals.store(true);
  return wide.empty();
}

int ha_duckdb::open(const char *, int, uint)
{
  DBUG_ENTER("ha_duckdb::open");

  if (!(share= get_share()))
    DBUG_RETURN(1);
  thr_lock_data_init(&share->lock, &lock, nullptr);
  warn_about_doubles(table);

  DBUG_RETURN(0);
}

int ha_duckdb::close(void)
{
  DBUG_ENTER("ha_duckdb::close");
  rnd_end();
  m_saved_rows.reset();
  DBUG_RETURN(0);
}

/* ----- DML helpers ----- */

static int execute_dml(THD *thd, DMLConvertor *convertor,
                       bool must_change_a_row= false,
                       bool returns_duplicate= false)
{
  if (convertor->check())
    return HA_DUCKDB_DML_ERROR;

  auto query= convertor->translate();
  auto *ctx= get_duckdb_context(thd);
  if (ctx->savepoints().are_set())
  {
    std::string error;
    if (ctx->save_rows(convertor->table(),
                       {{},
                        {},
                        {},
                        convertor->changes_a_row(),
                        convertor->old_row_condition(),
                        convertor->adds_a_row(),
                        convertor->new_key()},
                       error))
    {
      report_duckdb_error(thd, error, HA_DUCKDB_DML_ERROR);
      return HA_DUCKDB_DML_ERROR;
    }
  }
  auto query_result= myduck::duckdb_query(ctx->get_connection(), query);

  if (query_result->HasError())
  {
    /* The server prints the key of the row, DuckDB what it compares */
    if (returns_duplicate && is_duplicate_key_error(query_result->GetError()))
      return HA_ERR_FOUND_DUPP_KEY;
    report_duckdb_error(current_thd, query_result->GetError(),
                        HA_DUCKDB_DML_ERROR);
    return HA_DUCKDB_DML_ERROR;
  }

  ctx->statement_wrote();
  if (must_change_a_row)
  {
    auto changed= query_result->Fetch();
    if (!changed || !changed->size() ||
        changed->GetValue(0, 0).GetValue<int64_t>() == 0)
      return HA_ERR_KEY_NOT_FOUND;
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
                               TABLE *table);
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

static bool table_in_foreign_key(THD *thd, TABLE *table, bool *in_fk);

static bool has_savepoint(THD *thd)
{
  if (myduck::thd_is_row_injection(thd) || myduck::CdcStage::Active())
    return false;
  /* The server hides the savepoints from a trigger or stored function */
  auto *ctx= get_duckdb_context(thd);
  return thd->transaction->savepoints || ctx->savepoints().are_set() ||
         (thd->in_sub_stmt && ctx->has_savepoint());
}

static int begin_undoable_statement(THD *thd)
{
  std::string error;
  if (!has_savepoint(thd) ||
      !get_duckdb_context(thd)->begin_undoable_statement(error))
    return 0;
  report_duckdb_error(thd, error, HA_DUCKDB_APPEND_ERROR);
  return HA_DUCKDB_APPEND_ERROR;
}

/*
  A table that takes part in a FOREIGN KEY is never batched. DuckDB checks the
  constraint when the row reaches it, and the buffered rows are flushed in
  table-name order, not in write order, so a child could reach DuckDB before
  its parent. Its rows go to DuckDB at once, after the rows buffered so far
  have been flushed. The other tables of the transaction are buffered anew.
*/
static int get_batch_state(THD *thd, bool insert_only, TABLE *table,
                           myduck::BatchState *batch_state,
                           bool one_by_one= false)
{
  auto *ctx= get_duckdb_context(thd);

  /*
    Also when the variable was switched OFF meanwhile: a transaction that
    started batching keeps its batch state.
  */
  const myduck::BatchState cur_state= ctx->get_batch_state();
  bool in_fk= false;
  if ((dml_in_batch || myduck::CdcStage::Active() ||
       cur_state == myduck::BatchState::IN_INSERT_ONLY_BATCH ||
       cur_state == myduck::BatchState::IN_MIX_BATCH) &&
      table_in_foreign_key(thd, table, &in_fk))
    return HA_DUCKDB_DML_ERROR;
  if (in_fk && myduck::CdcStage::Active())
  {
    std::string error_msg= "staged apply cannot write this table; set "
                           "duckdb_cdc_apply_pipeline=OFF and "
                           "duckdb_cdc_inject_workers=1: " +
                           std::string(table->s->db.str) + "." +
                           table->s->table_name.str +
                           " takes part in a FOREIGN KEY";
    report_duckdb_error(current_thd, error_msg,
                        HA_DUCKDB_DML_ERROR);
    return HA_DUCKDB_DML_ERROR;
  }
  if (in_fk || one_by_one)
  {
    std::string error_msg;
    if (ctx->flush_appenders(error_msg))
    {
      report_duckdb_error(current_thd, error_msg,
                          HA_DUCKDB_APPEND_ERROR);
      return HA_DUCKDB_APPEND_ERROR;
    }
    if (int error= begin_undoable_statement(thd))
      return error;
    ctx->start_statement();
    *batch_state= myduck::BatchState::NOT_IN_BATCH;
    return 0;
  }

  if (int error= begin_undoable_statement(thd))
    return error;
  *batch_state= ctx->get_batch_state();

  const bool in_order=
      myduck::thd_is_row_injection(thd) || myduck::CdcStage::Active();
  const bool mixes_orders=
      ctx->has_buffered_rows() && ctx->rows_in_order() != in_order;
  ctx->set_rows_in_order(in_order);

  if ((*batch_state == myduck::BatchState::IN_INSERT_ONLY_BATCH &&
       !insert_only) ||
      mixes_orders)
  {
    std::string error_msg;
    if (ctx->flush_appenders(error_msg))
    {
      report_duckdb_error(current_thd, error_msg,
                          HA_DUCKDB_APPEND_ERROR);
      return HA_DUCKDB_APPEND_ERROR;
    }
    *batch_state= myduck::BatchState::UNDEFINED;
  }
  ctx->start_statement();

  if (*batch_state == myduck::BatchState::UNDEFINED)
  {
    if (!dml_in_batch && !myduck::CdcStage::Active())
      *batch_state= myduck::BatchState::NOT_IN_BATCH;
    else if (insert_only)
      *batch_state= myduck::BatchState::IN_INSERT_ONLY_BATCH;
    else
      *batch_state= myduck::BatchState::IN_MIX_BATCH;
    ctx->set_batch_state(*batch_state);
  }
  return 0;
}

/** The rows buffered so far, of all tables, go to DuckDB before the next one */
static int leave_batch(THD *thd)
{
  auto *ctx= get_duckdb_context(thd);
  std::string error;
  if (ctx->flush_appenders(error))
  {
    report_duckdb_error(thd, error, HA_DUCKDB_APPEND_ERROR);
    return HA_DUCKDB_APPEND_ERROR;
  }
  ctx->set_batch_state(myduck::BatchState::NOT_IN_BATCH);
  return 0;
}

/**
  Whether a row event inserts into a table without a primary key, between
  changes that are batched by key
*/
static bool inserts_between_changes(THD *thd, const TABLE *table)
{
  return table->s->primary_key == MAX_KEY &&
         myduck::thd_is_row_injection(thd) && !myduck::CdcStage::Active() &&
         get_duckdb_context(thd)->get_batch_state() ==
             myduck::BatchState::IN_MIX_BATCH;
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

/* ----- DML operations ----- */

static bool is_checked_key(const KEY &key)
{
  bool checked= key.flags & HA_NOSAME;
  for (uint i= 0; checked && i < key.user_defined_key_parts; i++)
    checked= !(key.key_part[i].key_part_flag & HA_PART_KEY_SEG);
  return checked;
}

static bool has_null_part(const KEY &key)
{
  for (uint i= 0; i < key.user_defined_key_parts; i++)
    if (key.key_part[i].field->is_null())
      return true;
  return false;
}

static uint64_t hash_bytes(const void *data, size_t length)
{
  return duckdb::Hash(static_cast<const char *>(data), length);
}

/*
  Hash value of what DuckDB compares. For text that is not the same as in
  MariaDB, and a DECIMAL with more than 38 digits can be a DOUBLE there. The
  hash of MariaDB has 32 bits only.
*/
static uint64_t hash_key_part(Field *field, bool has_weights, bool is_exact)
{
  if (is_long_decimal(field))
  {
    if (is_exact)
    {
      const std::string text= long_decimal_text(field);
      return hash_bytes(text.data(), text.size());
    }
    const double value= field->val_real();
    return hash_bytes(&value, sizeof(value));
  }
  const auto type= field->real_type();
  if (type == MYSQL_TYPE_BIT)
    return duckdb::Hash<uint64_t>((uint64_t) field->val_int());
  StringBuffer<MAX_FIELD_WIDTH> buffer;
  if (has_weights && is_text_key(field))
  {
    const String *value= field->val_str(&buffer);
    const std::string weights= myduck::weights_of_text(
        field->charset(), value->ptr(), value->length());
    return hash_bytes(weights.data(), weights.size());
  }
  const bool binary= field->charset() == &my_charset_bin ||
                     is_uuid_field(field) || is_inet_field(field);
  if (type == MYSQL_TYPE_VARCHAR && binary)
  {
    const String *value= field->val_str(&buffer);
    return hash_bytes(value->ptr(), value->length());
  }
  const bool text= (type == MYSQL_TYPE_STRING || type == MYSQL_TYPE_VARCHAR ||
                    type == MYSQL_TYPE_ENUM || type == MYSQL_TYPE_SET) &&
                   !binary;
  if (!text)
    return hash_bytes(field->ptr, field->pack_length());
  const String *value= field->val_str(&buffer);
  size_t length= value->length();
  /* 'a' and 'a ' are one key */
  while (has_padded_key(field) && length && value->ptr()[length - 1] == ' ')
    length--;
  std::string unused;
  const std::string key= myduck::collation_key(
      value->ptr(), length,
      myduck::get_duckdb_collation(field->charset(), unused));
  return hash_bytes(key.data(), key.size());
}

/** Each column has a hash of its own: ('ab', 'c') is not ('a', 'bc') */
static uint64_t hash_key(const KEY &key, bool has_weights, bool is_exact)
{
  uint64_t hash= 0;
  for (uint i= 0; i < key.user_defined_key_parts; i++)
    hash= duckdb::CombineHash(
        hash, hash_key_part(key.key_part[i].field, has_weights, is_exact));
  return hash;
}

/** Hash values of the unique keys in record[0] */
static std::vector<uint64_t> hash_keys(const TABLE *table,
                                       bool primary_has_weights)
{
  std::vector<uint64_t> hashes;
  for (uint index= 0; index < table->s->keys; index++)
  {
    const KEY &key= table->key_info[index];
    if (!is_checked_key(key) || has_null_part(key))
      continue;
    hashes.push_back(duckdb::Hash<uint64_t>(
        hash_key(key, index != table->s->primary_key || primary_has_weights,
                 false) +
        index));
  }
  return hashes;
}

/*
  A Bloom filter over the unique keys of the table. A key that is not in it is
  free, so most rows of a load need no query and can go to DuckDB in batches.
*/
struct myduck::KeyFilter
{
  static constexpr size_t BITS_PER_KEY= 24;
  static constexpr uint PROBES= 4;
  /* Filling takes about this long for a row of the table */
  static constexpr double FILL_MICROSECONDS= 0.5;
  static constexpr ulonglong MAX_ROWS= 50 * 1000 * 1000;

  std::vector<uint64_t> bits;
  ulonglong rows= 0;
  ulonglong capacity= 0;
  ulonglong table_rows= ULONGLONG_MAX;
  ulonglong query_microseconds= 0;
  bool primary_has_weights= false;

  /* Calls the visitor for each bit of each key in record[0] until it fails */
  template <typename VISITOR>
  bool visit(const TABLE *table, VISITOR visitor)
  {
    const uint64_t mask= bits.size() * 64 - 1;
    for (uint64_t hash : hash_keys(table, primary_has_weights))
    {
      const uint64_t step= duckdb::Hash<uint64_t>(hash) | 1;
      bool in_filter= true;
      for (uint i= 0; i < PROBES; i++, hash+= step)
        in_filter&= visitor(bits[(hash & mask) / 64],
                            uint64_t(1) << ((hash & mask) % 64));
      if (in_filter)
        return true;
    }
    return false;
  }

  bool may_have(const TABLE *table)
  {
    return visit(table, [](uint64_t word, uint64_t bit) {
      return (word & bit) != 0;
    });
  }

  void add(const TABLE *table)
  {
    visit(table, [](uint64_t &word, uint64_t bit) {
      word|= bit;
      return false;
    });
    rows++;
  }
};

int ha_duckdb::fill_key_filter(THD *thd)
{
  auto &filter= *m_key_filter;
  uint keys= 0;
  std::vector<Field *> fields;
  std::string columns;
  for (uint index= 0; index < table->s->keys; index++)
  {
    const KEY &key= table->key_info[index];
    if (!is_checked_key(key))
      continue;
    keys++;
    for (uint i= 0; i < key.user_defined_key_parts; i++)
    {
      Field *field= key.key_part[i].field;
      if (std::find(fields.begin(), fields.end(), field) != fields.end())
        continue;
      fields.push_back(field);
      columns+= (columns.empty() ? "" : ", ") +
                quote_duckdb_identifier(std::string(field->field_name.str,
                                                    field->field_name.length));
    }
  }
  if (!keys)
    return 0;

  filter.capacity= std::max<ulonglong>(filter.rows, filter.table_rows) * 2;
  filter.capacity= std::max<ulonglong>(filter.capacity, 100000);
  size_t words= 1;
  while (words * 64 < filter.capacity * keys * myduck::KeyFilter::BITS_PER_KEY)
    words*= 2;
  filter.bits.assign(words, 0);
  filter.rows= 0;

  DatabaseTableNames names(table->s->normalized_path.str);
  auto result= get_duckdb_context(thd)->get_connection().Submit(
      "SELECT " + columns + " FROM " + quote_duckdb_identifier(names.db_name) +
      "." + quote_duckdb_identifier(names.table_name));
  if (result->HasError())
  {
    report_duckdb_error(current_thd, result->GetError(),
                        HA_DUCKDB_DML_ERROR);
    return HA_DUCKDB_DML_ERROR;
  }
  auto stream=
      std::make_unique<myduck::DuckdbChunkStream>(std::move(result));
  const std::string new_row(reinterpret_cast<const char *>(table->record[0]),
                            table->s->reclength);
  for (Field **field= table->field; *field; ++field)
    bitmap_set_bit(table->write_set, (*field)->field_index);
  int error= 0;
  while (!error && !stream->HasError())
  {
    auto chunk= stream->Fetch();
    if (!chunk || !chunk->size())
      break;
    if (thd_killed(thd))
      error= HA_ERR_ABORTED_BY_USER;
    for (size_t row= 0; !error && row < chunk->size(); row++)
    {
      for (size_t i= 0; i < fields.size(); i++)
      {
        duckdb::Value value= chunk->GetValue(i, row);
        store_duckdb_field_in_mysql_format(fields[i], value, thd);
      }
      filter.add(table);
    }
  }
  memcpy(table->record[0], new_row.data(), new_row.size());
  if (!error && stream->HasError())
  {
    report_duckdb_error(current_thd, stream->GetError(),
                        HA_DUCKDB_DML_ERROR);
    error= HA_DUCKDB_DML_ERROR;
  }
  return error;
}

/*
  Filling the filter reads all keys of the table, so it waits until the queries
  of find_duplicate() have taken as long as that.
*/
int ha_duckdb::check_key_filter(THD *thd, bool *may_be_taken)
{
  *may_be_taken= true;
  if (!m_key_filter)
  {
    auto &known=
        get_duckdb_context(thd)->key_filters()[table->s->normalized_path.str];
    if (!known)
    {
      known= std::make_shared<myduck::KeyFilter>();
      known->primary_has_weights= key_has_weights(thd);
    }
    m_key_filter= known;
  }
  if (std::none_of(table->key_info, table->key_info + table->s->keys,
                   is_checked_key))
  {
    *may_be_taken= false;
    return 0;
  }
  auto &filter= *m_key_filter;
  if (filter.bits.empty())
  {
    if (filter.query_microseconds < 10000)
      return 0;
    if (filter.table_rows == ULONGLONG_MAX)
    {
      DatabaseTableNames names(table->s->normalized_path.str);
      auto result= myduck::duckdb_query(
          get_duckdb_context(thd)->get_connection(),
          "SELECT count(*) FROM " + quote_duckdb_identifier(names.db_name) +
              "." + quote_duckdb_identifier(names.table_name));
      auto count= result->HasError() ? nullptr : result->Fetch();
      filter.table_rows= count && count->size()
                             ? count->GetValue(0, 0).GetValue<uint64_t>()
                             : ULONGLONG_MAX - 1;
    }
    if (filter.table_rows > myduck::KeyFilter::MAX_ROWS ||
        filter.query_microseconds <
            filter.table_rows * myduck::KeyFilter::FILL_MICROSECONDS)
      return 0;
  }
  else if (filter.rows < filter.capacity)
  {
    *may_be_taken= filter.may_have(table);
    return 0;
  }
  else if (filter.rows > myduck::KeyFilter::MAX_ROWS)
  {
    /* Too large for the memory: back to a query for each row */
    filter.bits= std::vector<uint64_t>();
    filter.table_rows= filter.rows;
    return 0;
  }

  myduck::BatchState unused;
  int error= get_batch_state(thd, true, table, &unused, true);
  if (!error)
    error= fill_key_filter(thd);
  if (!error && !filter.bits.empty())
    *may_be_taken= filter.may_have(table);
  return error;
}

/*
  For INSERT IGNORE, REPLACE and INSERT ... ON DUPLICATE KEY UPDATE the server
  must hear about a taken key before DuckDB does: a violated constraint ends the
  DuckDB transaction. All unique keys are checked, although DuckDB itself only
  enforces the primary key.
*/
int ha_duckdb::find_duplicate(THD *thd, bool only_primary)
{
  m_duplicate.reset();
  if (thd_killed(thd))
    return HA_ERR_ABORTED_BY_USER;
  std::vector<Field *> fields;
  for (Field **field= table->field; *field; field++)
    if ((*field)->invisible < INVISIBLE_SYSTEM)
      fields.push_back(*field);

  for (uint index= 0; index < table->s->keys; index++)
  {
    const KEY &key= table->key_info[index];
    if (!is_checked_key(key) || has_null_part(key) ||
        (only_primary && index != table->s->primary_key))
      continue;
    ReadByKeyConvertor convertor(table, key, fields);
    convertor.set_key_rule(key_rule(thd, index));
    auto result= myduck::duckdb_query(
        get_duckdb_context(thd)->get_connection(), convertor.translate());
    if (result->HasError())
    {
      report_duckdb_error(current_thd, result->GetError(),
                          HA_DUCKDB_DML_ERROR);
      return HA_DUCKDB_DML_ERROR;
    }
    auto row= result->Fetch();
    if (!row || !row->size())
      continue;
    m_duplicate= std::make_unique<DuplicateRow>();
    m_duplicate->key= index;
    m_duplicate->fields= std::move(fields);
    m_duplicate->row= std::move(row);
    m_duplicate_key= index;
    return HA_ERR_FOUND_DUPP_KEY;
  }
  return 0;
}

/* Fills another record than record[0], which holds the new row */
void ha_duckdb::store_duplicate(uchar *buf)
{
  auto &duplicate= *m_duplicate;
  const std::string new_row(reinterpret_cast<const char *>(table->record[0]),
                            table->s->reclength);
  std::vector<Field_blob *> blob_fields;
  for (uint i= 0; i < table->s->blob_fields; i++)
    blob_fields.push_back(
        static_cast<Field_blob *>(table->field[table->s->blob_field[i]]));
  duplicate.blobs.resize(blob_fields.size());
  for (size_t i= 0; i < blob_fields.size(); i++)
    blob_fields[i]->swap(duplicate.blobs[i], false);

  for (Field **field= table->field; *field; ++field)
    bitmap_set_bit(table->write_set, (*field)->field_index);
  store_row(*duplicate.row, 0, duplicate.fields, table->record[0]);
  memcpy(buf, table->record[0], table->s->reclength);

  for (size_t i= 0; i < blob_fields.size(); i++)
    blob_fields[i]->swap(duplicate.blobs[i], false);
  memcpy(table->record[0], new_row.data(), new_row.size());
}

/*
  DuckDB stores VIRTUAL columns, too, so that queries can read them there.
  MariaDB computes only the ones that a statement names. A value that does not
  fit is an error in none of them, but a warning when it is read.
*/
static void compute_virtual_columns(TABLE *table)
{
  if (!table->vfield)
    return;
  THD *thd= table->in_use;
  const bool abort_on_warning= thd->abort_on_warning;
  const enum_check_fields check= thd->count_cuted_fields;
  const sql_mode_t mode= thd->variables.sql_mode;
  thd->abort_on_warning= false;
  thd->count_cuted_fields= CHECK_FIELD_IGNORE;
  thd->variables.sql_mode&=
      ~(MODE_PAD_CHAR_TO_FULL_LENGTH | MODE_STRICT_TRANS_TABLES |
        MODE_STRICT_ALL_TABLES);
  MY_BITMAP *old_maps[2];
  dbug_tmp_use_all_columns(table, old_maps, &table->read_set,
                           &table->write_set);
  for (Field **field= table->vfield; *field; field++)
    if (!(*field)->stored_in_db())
      table->update_virtual_field(*field, true);
  dbug_tmp_restore_column_maps(&table->read_set, &table->write_set, old_maps);
  thd->variables.sql_mode= mode;
  thd->count_cuted_fields= check;
  thd->abort_on_warning= abort_on_warning;
}

/**
  Whether an INSERT looks for its key itself. DuckDB reports a taken key only
  when the batch is written, too late for a handler of a stored program.
*/
bool ha_duckdb::has_checked_primary_key(THD *thd) const
{
  return table->s->primary_key != MAX_KEY && !myduck::ignore_pk &&
         !myduck::thd_is_row_injection(thd);
}

/**
  Without a handler the late error of a batch does as well, as in a transaction
  without a program, if the program has started the transaction. The callers of a
  program are not known here, so only the program of a CALL can be told to have
  none.
*/
static bool may_handle_errors(THD *thd)
{
  if (!thd->spcont)
    return false;
  sp_head *program= thd->spcont->m_sp;
  const Query_arena *caller= thd->spcont->callers_arena;
  if (thd->in_sub_stmt || !program || !caller || !caller->is_conventional() ||
      !get_duckdb_context(thd)->began_in_program())
    return true;
  for (uint i= 0; sp_instr *instruction= program->get_instr(i); i++)
    if (dynamic_cast<sp_instr_hpush_jump *>(instruction))
      return true;
  return false;
}

/** The primary key of this row is an id of get_auto_increment() */
bool ha_duckdb::has_generated_key() const
{
  if (!insert_id_for_cur_row || insert_id_for_cur_row < m_generated_ids.next ||
      insert_id_for_cur_row >= m_generated_ids.end ||
      !table->next_number_field || table->s->primary_key == MAX_KEY)
    return false;
  const KEY &key= table->key_info[table->s->primary_key];
  return key.user_defined_key_parts == 1 &&
         key.key_part[0].field->field_index ==
             table->next_number_field->field_index;
}

/** Also a row that this statement did not have to check */
void ha_duckdb::add_to_key_filter(THD *thd)
{
  if (!m_key_filter)
  {
    auto &filters= get_duckdb_context(thd)->key_filters();
    if (filters.empty())
      return;
    const auto known= filters.find(table->s->normalized_path.str);
    if (known == filters.end())
      return;
    m_key_filter= known->second;
  }
  if (!m_key_filter->bits.empty())
    m_key_filter->add(table);
}

int ha_duckdb::lock_new_keys(THD *thd)
{
  if (table->s->primary_key == MAX_KEY || myduck::thd_is_row_injection(thd) ||
      myduck::CdcStage::Active() ||
      !get_duckdb_context(thd)->may_lock_keys(m_reports_duplicates) ||
      (thd_sql_command(thd) == SQLCOM_ALTER_TABLE ||
       thd_sql_command(thd) == SQLCOM_CREATE_TABLE))
    return 0;
  auto keys= hash_keys(table, true);
  const uint64_t name= duckdb::Hash(table->s->normalized_path.str,
                                    table->s->normalized_path.length);
  for (auto &key : keys)
    key= duckdb::CombineHash(key, name);
  return get_duckdb_context(thd)->lock_keys(thd, keys, m_reports_duplicates);
}

/**
  Whether a transaction inserts a primary key for the second time. If it has
  deleted rows meanwhile, find_duplicate() has the last word. A single statement
  need not know, for it fails as a whole.
*/
int ha_duckdb::check_inserted_keys(THD *thd)
{
  if (!(thd->spcont ||
        thd_test_options(thd, OPTION_NOT_AUTOCOMMIT | OPTION_BEGIN)) ||
      myduck::CdcStage::Active() || !has_checked_primary_key(thd) ||
      thd_sql_command(thd) == SQLCOM_ALTER_TABLE)
    return 0;
  const uint64_t hash= hash_key(table->key_info[table->s->primary_key], true, true);
  const uint64_t name= duckdb::Hash(table->s->normalized_path.str,
                                    table->s->normalized_path.length);
  auto &keys= get_duckdb_context(thd)->inserted_keys();
  const bool is_new= !keys.add(hash ^ name);
  if (is_new || m_reports_duplicates)
    return 0;
  if (!keys.is_exact())
  {
    m_looks_for_padded_key= true;
    return 0;
  }
  m_duplicate_key= table->s->primary_key;
  return HA_ERR_FOUND_DUPP_KEY;
}

/** @param is_changed  tells whether the statement changes a column */
template <typename CHANGED>
static bool changes_unique_key(const TABLE *table, CHANGED is_changed)
{
  for (uint index= 0; index < table->s->keys; index++)
  {
    const KEY &key= table->key_info[index];
    for (uint i= 0; (key.flags & HA_NOSAME) && i < key.user_defined_key_parts; i++)
      if (is_changed(key.key_part[i].field))
        return true;
  }
  return false;
}

static int refuse_without_row_id()
{
  my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_DML_ERROR,
           "this change needs a primary key in DuckDB, because the table has a "
           "column named rowid",
           "DuckDB");
  return HA_DUCKDB_DML_ERROR;
}

/** A row event goes to the tables of the applier, which merges them itself */
int ha_duckdb::stage_row(RowEvent event, const uchar *old_row)
{
  THD *thd= ha_thd();
  auto *ctx= get_duckdb_context(thd);
  myduck::BatchState state;
  if (int ret= get_batch_state(thd, event == RowEvent::INSERT, table, &state))
    return ret;
  const longlong row_id= event != RowEvent::INSERT &&
                                 table->s->primary_key == MAX_KEY
                             ? ambiguous_row_id()
                             : -1;
  if (event == RowEvent::UPDATE)
  {
    if (row_id == DMLConvertor::ALL_COLUMNS)
      return refuse_without_row_id();
    compute_virtual_columns(table);
  }
  int ret= 0;
  switch (event)
  {
  case RowEvent::INSERT:
    if (m_first_write)
    {
      build_duckdb_blob_map(table->field, &m_blob_map);
      m_first_write= false;
    }
    if ((ret= ctx->append_row_insert(table, &m_blob_map)))
      return ret;
    srv_duckdb_status.duckdb_rows_insert_in_batch++;
    break;
  case RowEvent::UPDATE:
    if ((ret= ctx->append_row_update(table, row_id, old_row)))
      return ret;
    srv_duckdb_status.duckdb_rows_update_in_batch++;
    break;
  case RowEvent::DELETE:
    if ((ret= ctx->append_row_delete(table, row_id)))
      return ret;
    srv_duckdb_status.duckdb_rows_delete_in_batch++;
  }
  if (event == RowEvent::INSERT ||
      (event == RowEvent::UPDATE && table->found_next_number_field))
    note_given_id();
  return 0;
}

static bool has_unique_key(const TABLE *table)
{
  for (uint i= 0; i < table->s->keys; i++)
    if (table->key_info[i].flags & HA_NOSAME)
      return true;
  return false;
}

/** Hash values of the unique keys in the row, also with the name of the table */
std::vector<uint64_t> ha_duckdb::hash_row(const uchar *row)
{
  const auto move= [&](my_ptrdiff_t distance) {
    for (uint i= 0; distance && i < table->s->fields; i++)
      table->field[i]->move_field_offset(distance);
  };
  const my_ptrdiff_t distance= row - table->record[0];
  move(distance);
  auto keys= hash_keys(table, true);
  move(-distance);
  const uint64_t name= duckdb::Hash(table->s->normalized_path.str,
                                    table->s->normalized_path.length);
  for (auto &key : keys)
    key= duckdb::CombineHash(key, name);
  return keys;
}

/**
  A parallel applier waits here for others that change the same row, see
  ParallelApply.
  @param old_row  as it was, if an UPDATE changes a unique key. The row itself is in
                  record[0].
*/
int ha_duckdb::claim_applied_row(THD *thd, bool is_new, const uchar *old_row)
{
  auto *ctx= get_duckdb_context(thd);
  if (!ctx->applies_in_parallel() || !myduck::thd_is_row_injection(thd))
    return 0;
  auto &rows= ctx->applied_rows();
  if (table->s->primary_key == MAX_KEY)
  {
    if (!is_new)
      if (int error= see_earlier_transactions(thd))
        return error;
    ctx->set_has_applied_rows();
    rows.add_without_key(duckdb::Hash(table->s->normalized_path.str,
                                      table->s->normalized_path.length),
                         is_new && !has_unique_key(table));
    return 0;
  }
  bool has_foreign_keys= false, has_unknown_key= false;
  if (table_in_foreign_key(thd, table, &has_foreign_keys))
    return HA_DUCKDB_DML_ERROR;
  for (uint i= 0; i < table->s->keys; i++)
    has_unknown_key|= table->key_info[i].flags & HA_NOSAME &&
                      !is_checked_key(table->key_info[i]);
  if (has_foreign_keys || has_unknown_key)
    if (int error= see_earlier_transactions(thd))
      return error;
  if (has_unknown_key)
  {
    ctx->set_has_applied_rows();
    rows.set_unknown();
    myduck::parallel_apply.set_unknown(ctx);
    if (ctx->restarted_later())
      return 0;
    if (int error= restart_later_appliers(thd))
      return error;
    ctx->set_restarted_later();
    return 0;
  }

  auto keys= hash_row(table->record[0]);
  if (old_row)
  {
    const auto old_keys= hash_row(old_row);
    keys.insert(keys.end(), old_keys.begin(), old_keys.end());
  }
  using Answer= myduck::ParallelApply::Answer;
  for (;;)
  {
    ApplierWait wait(thd, 0);
    const auto answer= myduck::parallel_apply.claim(
        ctx, keys, [thd](THD *later) { restart_later_applier(thd, later); });
    if (answer == Answer::CLAIMED)
      break;
    if (answer == Answer::FULL)
    {
      if (wait_for_earlier_commits(thd, false, false))
        return HA_ERR_GENERIC;
      myduck::parallel_apply.set_unknown(ctx);
      continue;
    }
    if (answer == Answer::STALE)
    {
      if (ctx->has_applied_rows())
        return repeat_applied(thd);
      std::string error;
      if (ctx->renew_snapshot(error))
      {
        report_duckdb_error(thd, error, HA_ERR_GENERIC);
        return HA_ERR_GENERIC;
      }
      continue;
    }
    wait.wait(false);
    if (thd->killed)
    {
      thd->send_kill_message();
      return HA_ERR_ABORTED_BY_USER;
    }
  }
  ctx->set_has_applied_rows();
  rows.add(keys);
  return 0;
}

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
  if (buf == table->record[0])
    compute_virtual_columns(table);
  if (myduck::CdcStage::Active())
  {
    ret= stage_row(RowEvent::INSERT, nullptr);
    dbug_tmp_restore_column_map(&table->read_set, org_bitmap);
    DBUG_RETURN(ret);
  }

  myduck::BatchState batch_state;
  bool may_be_taken= false;
  m_looks_for_padded_key= may_have_padded_key(thd);
  if (m_errors_checked != thd->query_id)
  {
    m_errors_checked= thd->query_id;
    m_may_handle_errors= may_handle_errors(thd);
  }
  /*
    An INSERT that fails after a SAVEPOINT must leave the transaction as it is,
    and the statement that writes its batch would be too late
  */
  get_duckdb_context(thd)->key_use().needs_free= true;
  const bool reports_duplicates=
      m_reports_duplicates ||
      ((has_savepoint(thd) ||
        (m_may_handle_errors && has_checked_primary_key(thd))) &&
       !has_generated_key());
  ret= claim_applied_row(thd, true);
  if (!ret)
    ret= lock_new_keys(thd);
  if (!ret)
    ret= check_inserted_keys(thd);
  if (!ret && reports_duplicates)
    ret= check_key_filter(thd, &may_be_taken);
  if (!ret)
    ret= get_batch_state(thd, true, table, &batch_state,
                         may_be_taken || m_looks_for_padded_key ||
                             inserts_between_changes(thd, table));
  if (!ret && m_looks_for_padded_key && !reports_duplicates)
    ret= find_duplicate(thd, true);
  if (!ret && may_be_taken)
  {
    const ulonglong start= microsecond_interval_timer();
    ret= find_duplicate(thd, !m_reports_duplicates);
    m_key_filter->query_microseconds+= microsecond_interval_timer() - start;
  }
  if (ret)
  {
    get_duckdb_context(thd)->inserted_keys().undo_last();
    dbug_tmp_restore_column_map(&table->read_set, org_bitmap);
    DBUG_RETURN(ret);
  }

  if (batch_state == myduck::BatchState::NOT_IN_BATCH)
  {
    InsertConvertor convertor(table, false);
    ret= execute_dml(thd, &convertor, false, !m_reports_duplicates);
    if (ret == HA_ERR_FOUND_DUPP_KEY)
      m_duplicate_key= table->s->primary_key;
    if (ret == 0)
      srv_duckdb_status.duckdb_rows_insert++;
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
      srv_duckdb_status.duckdb_rows_insert_in_batch++;
    else if (!thd->is_error())
    {
      /* Appender failed (e.g. table not yet created during ALTER TABLE).
         Fall back to non-batch SQL insert. */
      InsertConvertor convertor(table, false);
      ret= leave_batch(thd);
      if (!ret)
        ret= execute_dml(thd, &convertor);
      if (ret == 0)
        srv_duckdb_status.duckdb_rows_insert++;
    }
  }

  if (ret == 0)
  {
    note_given_id();
    add_to_key_filter(thd);
  }
  else
    get_duckdb_context(thd)->inserted_keys().undo_last();
  dbug_tmp_restore_column_map(&table->read_set, org_bitmap);
  DBUG_RETURN(ret);
}

static std::string sequence_literal(const std::string &db_name,
                                    const std::string &sequence)
{
  /*
    The qualified sequence name is a quoted identifier nested inside a
    single-quoted string literal argument to nextval(). Escape the inner
    identifiers (doubling ") and then escape the result for the enclosing
    literal (doubling ') so a crafted schema/table name cannot inject SQL
    (MDEV-40653).
  */
  const std::string qualified=
      quote_duckdb_identifier(db_name) + "." + quote_duckdb_identifier(sequence);
  std::string literal= "'";
  for (char c : qualified)
  {
    if (c == '\'')
      literal.push_back('\'');
    literal.push_back(c);
  }
  return literal + "'";
}

static bool query_ids(duckdb::Connection &con, const std::string &query,
                      std::vector<ulonglong> &ids)
{
  auto result= myduck::duckdb_query(con, query);
  if (result == nullptr || result->HasError())
    return true;
  try
  {
    auto chunk= result->Fetch();
    if (chunk == nullptr || chunk->size() == 0)
      return true;
    ids.clear();
    for (duckdb::idx_t i= 0; i < chunk->ColumnCount(); i++)
    {
      const auto value= chunk->GetValue(i, 0);
      if (value.IsNull())
        return true;
      const auto number= value.GetValue<duckdb::hugeint_t>();
      ids.push_back(number < 0 ? 0 : (ulonglong) number.lower);
    }
    return false;
  }
  catch (...)
  {
    return true;
  }
}

static std::string highest_id_query(const std::string &db_name,
                                    const std::string &table_name,
                                    const Field *field)
{
  return "SELECT coalesce(max(" +
         quote_duckdb_identifier(std::string(field->field_name.str,
                                             field->field_name.length)) +
         "), 0)::HUGEINT FROM " + quote_duckdb_identifier(db_name) + "." +
         quote_duckdb_identifier(table_name);
}

static bool sequence_position(duckdb::Connection &con,
                              const std::string &db_name,
                              const std::string &sequence, ulonglong &next)
{
  try
  {
    auto &context= *con.context;
    context.RunFunctionInTransaction([&]() {
      const int64_t counter=
          duckdb::Catalog::GetEntry<duckdb::SequenceCatalogEntry>(
              context,
              duckdb::QualifiedName(duckdb::Identifier::InvalidCatalog(),
                                    duckdb::Identifier(db_name),
                                    duckdb::Identifier(sequence)))
              .GetData()
              .counter;
      next= counter < 0 ? (ulonglong) LONGLONG_MAX + 1 : (ulonglong) counter;
    });
    return false;
  }
  catch (...)
  {
    return true;
  }
}

static std::string autoinc_sequence_of(THD *thd, const std::string &db_name,
                                       const std::string &table_name)
{
  auto *ctx= get_duckdb_context(thd);
  if (!ctx || !ctx->has_connection())
    return "";
  try
  {
    return myduck::current_autoinc_sequence(ctx->get_connection(), db_name,
                                            table_name);
  }
  catch (...)
  {
    return "";
  }
}

/** The highest id that fits the column and a sequence */
static ulonglong highest_possible_id(const Field *field)
{
  const uint bits= field->pack_length() * 8 - (field->is_unsigned() ? 0 : 1);
  return field->result_type() == INT_RESULT && bits < 63
             ? (1ULL << bits) - 1
             : (ulonglong) LONGLONG_MAX;
}

/*
  Reserve ids for an AUTO_INCREMENT column from the DuckDB sequence backing it:
  at least @p need of them, consecutive, and up to @p want. At the end of the
  range of the column there can be fewer, but not fewer than @p least. They lie
  above every id in the table and above @p given. Returns an empty range if there is
  no sequence, it is exhausted, or on any error.

  A row that brings its own id does not move the sequence, so ids that are
  already used are skipped here. A DuckDB-side writer can take ids from the same
  sequence at the same time; the count of a block then does not match and the
  next one is tried.
*/
static Duckdb_share::Autoinc_range
reserve_autoinc_block(THD *thd, const std::string &db_name,
                      const std::string &table_name, const Field *field,
                      ulonglong given, ulonglong least, ulonglong need,
                      ulonglong want)
{
  const std::string sequence= autoinc_sequence_of(thd, db_name, table_name);
  if (sequence.empty())
    return {0, 0};
  auto &con= get_duckdb_context(thd)->get_connection();
  const std::string literal= sequence_literal(db_name, sequence);

  std::vector<ulonglong> ids;
  if (query_ids(con, highest_id_query(db_name, table_name, field), ids))
    return {0, 0};
  const ulonglong used= std::max(given, ids[0]);
  ulonglong next= 0;
  if (sequence_position(con, db_name, sequence, next))
    return {0, 0};
  /*
    A sequence ends at the highest signed number, and asking for more would end
    the transaction. Above it only the table itself tells which ids are free.
  */
  if (used >= (ulonglong) LONGLONG_MAX)
  {
    if (!field->is_unsigned() || field->pack_length() < 8 ||
        ULONGLONG_MAX - used <= least)
      return {0, 0};
    return {used + 1, used + 1 + std::min(want, ULONGLONG_MAX - used - 1)};
  }
  const ulonglong last_id= highest_possible_id(field);
  const ulonglong taken= std::max(used, next ? next - 1 : 0);
  const ulonglong left= last_id > taken ? last_id - taken : 0;
  if (left < least)
    return {0, 0};
  need= std::min(need, left);
  /* The rest of a block is lost when the table is closed */
  want= std::min(want, std::max(need, left / 100));

  const std::string query=
      "SELECT min(x), max(x) FROM (SELECT nextval(" + literal +
      ") AS x FROM range(" + std::to_string(want) + ")) t";
  auto separate= myduck::DuckdbManager::CreateConnection();
  auto &ids_con=
      separate && !sequence_position(*separate, db_name, sequence, next)
          ? *separate
          : con;
  for (int attempt= 0; attempt < 4; attempt++)
  {
    if (query_ids(ids_con, query, ids))
      return {0, 0};
    const ulonglong first= std::max(ids[0], used + 1), last= ids[1];
    if (ids[1] - ids[0] + 1 == want && last >= first && last - first + 1 >= need)
      return {first, last + 1};
    if (last < used &&
        query_ids(ids_con,
                  "SELECT setval(" + literal + ", " + std::to_string(used) +
                      ", true)",
                  ids))
      return {0, 0};
  }
  return {0, 0};
}

void Duckdb_share::note_given_id(ulonglong id)
{
  ulonglong highest= highest_given_id.load();
  while (highest < id && !highest_given_id.compare_exchange_weak(highest, id))
  {
  }
  Autoinc_range range= autoinc_range.load();
  while (range.next < range.end && id >= range.next)
  {
    const Autoinc_range rest=
        id + 1 < range.end ? Autoinc_range{id + 1, range.end}
                           : Autoinc_range{0, 0};
    if (autoinc_range.compare_exchange_weak(range, rest))
      break;
  }
}

void Duckdb_share::forget_ids()
{
  highest_given_id.store(0);
  sequence_next.store(0);
  autoinc_range.store({0, 0});
}

void ha_duckdb::note_given_id()
{
  Field *field= table->found_next_number_field;
  if (!field || field->is_null())
    return;
  const longlong id= field->val_int();
  if (id <= 0 && !field->is_unsigned())
    return;
  share->note_given_id((ulonglong) id);
  m_highest_written_id= std::max(m_highest_written_id, (ulonglong) id);
  if (!m_in_bulk_insert)
    move_sequence();
}

/*
  The share forgets its numbers when the table is closed. The sequence does not,
  and its position is visible to all transactions at once.
*/
void ha_duckdb::move_sequence()
{
  const ulonglong id= m_highest_written_id;
  m_highest_written_id= 0;
  if (!id || id < share->sequence_next.load() ||
      id >= (ulonglong) LONGLONG_MAX || myduck::CdcStage::Active())
    return;
  THD *thd= ha_thd();
  const DatabaseTableNames dt(table->s->normalized_path.str);
  const std::string sequence= autoinc_sequence_of(thd, dt.db_name, dt.table_name);
  if (sequence.empty())
    return;
  auto &con= get_duckdb_context(thd)->get_connection();
  mysql_mutex_lock(&share->autoinc_refill_mutex);
  ulonglong next= 0;
  std::vector<ulonglong> ids;
  if (!sequence_position(con, dt.db_name, sequence, next))
  {
    /* Keep some for the next rows, as get_auto_increment() does */
    const ulonglong last_id= highest_possible_id(table->found_next_number_field);
    const ulonglong more=
        std::min(autoinc_cache_size, last_id > id ? (last_id - id) / 100 : 0);
    if (next <= id &&
        !query_ids(con,
                   "SELECT setval(" + sequence_literal(dt.db_name, sequence) +
                       ", " + std::to_string(id + more) + ", true)",
                   ids))
    {
      next= id + more + 1;
      share->autoinc_range.store({id + 1, next});
    }
    share->sequence_next.store(next);
  }
  mysql_mutex_unlock(&share->autoinc_refill_mutex);
}

void ha_duckdb::update_create_info(HA_CREATE_INFO *create_info)
{
  if (!(create_info->used_fields & HA_CREATE_USED_AUTO))
  {
    info(HA_STATUS_AUTO);
    create_info->auto_increment_value= stats.auto_increment_value;
  }
}

/** Return reserved ids that no row got. No other session may use the table. */
void ha_duckdb::return_ids(duckdb::Connection &con)
{
  const Duckdb_share::Autoinc_range cached= share->autoinc_range.exchange({0, 0});
  if (cached.next >= cached.end)
    return;
  THD *thd= ha_thd();
  const DatabaseTableNames dt(table->s->normalized_path.str);
  const std::string sequence= autoinc_sequence_of(thd, dt.db_name, dt.table_name);
  ulonglong next= 0;
  std::vector<ulonglong> ids;
  if (!sequence.empty() &&
      !sequence_position(con, dt.db_name, sequence, next) &&
      next == cached.end)
    query_ids(con,
              "SELECT setval(" + sequence_literal(dt.db_name, sequence) + ", " +
                  std::to_string(cached.next) + ", false)",
              ids);
  share->sequence_next.store(0);
}

/** The lowest id that a row without an id can get, 0 if not known */
ulonglong ha_duckdb::next_id()
{
  const Duckdb_share::Autoinc_range cached= share->autoinc_range.load();
  if (cached.next < cached.end)
    return cached.next;
  THD *thd= ha_thd();
  const DatabaseTableNames dt(table->s->normalized_path.str);
  const std::string sequence= autoinc_sequence_of(thd, dt.db_name, dt.table_name);
  ulonglong next= 0;
  if (sequence.empty() ||
      sequence_position(get_duckdb_context(thd)->get_connection(), dt.db_name,
                        sequence, next))
    return 0;
  return next;
}

void ha_duckdb::start_bulk_insert(ha_rows, uint)
{
  m_in_bulk_insert= true;
}

int ha_duckdb::end_bulk_insert()
{
  m_in_bulk_insert= false;
  move_sequence();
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

  const uint64_t loaded= myduck::loaded_files.load();
  if (share->loaded_files.exchange(loaded) != loaded)
    share->autoinc_range.store({0, 0});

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
        m_generated_ids= {cur.next, cur.next + need};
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
    const ulonglong given= share->highest_given_id.load();
    const Duckdb_share::Autoinc_range block= reserve_autoinc_block(
        ha_thd(), dt.db_name, dt.table_name, table->found_next_number_field,
        given, increment, need, want);
    const ulonglong first= block.next;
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
    nb_desired_values=
        std::min(nb_desired_values, (block.end - first) / increment);
    need= nb_desired_values * increment;
    m_generated_ids= {first, first + need};
    share->autoinc_range.store({first + need, block.end});
    share->sequence_next.store(block.end);
    /* An id given meanwhile may lie in the new block. */
    const ulonglong given_now= share->highest_given_id.load();
    if (given_now != given)
      share->note_given_id(given_now);
    mysql_mutex_unlock(&share->autoinc_refill_mutex);

    *first_value= first;
    *nb_reserved_values= nb_desired_values;
    DBUG_VOID_RETURN;
  }
}

static bool changes_key(const uchar *old_row, const uchar *new_row,
                        TABLE *table)
{
  if (table->s->primary_key == MAX_KEY)
    return false;
  const KEY &key= table->key_info[table->s->primary_key];
  bool changed= false, same_key= true;
  for (uint i= 0; i < key.user_defined_key_parts; i++)
  {
    Field *field= key.key_part[i].field;
    changed|= calc_field_difference(old_row, new_row, table, field);
    same_key&= !field->cmp_offset(old_row - new_row);
  }
  return changed && !same_key;
}

static int gives_taken_key(THD *thd, const uchar *old_row,
                           const uchar *new_row, TABLE *table,
                           KeyRule rule)
{
  if (myduck::thd_is_row_injection(thd) ||
      !changes_key(old_row, new_row, table))
    return 0;

  FindKeyConvertor convertor(table);
  convertor.set_key_rule(rule);
  auto result= myduck::duckdb_query(
      get_duckdb_context(thd)->get_connection(), convertor.translate());
  if (result->HasError())
  {
    report_duckdb_error(current_thd, result->GetError(), HA_DUCKDB_DML_ERROR);
    return HA_DUCKDB_DML_ERROR;
  }
  auto chunk= result->Fetch();
  return chunk && chunk->size() ? HA_ERR_FOUND_DUPP_KEY : 0;
}

/** Whether the server has read the row for an event, see Rows_log_event */
static bool finds_row_of_event(THD *thd, const TABLE *table)
{
  return table->s->primary_key == MAX_KEY &&
         myduck::thd_is_row_injection(thd) && !myduck::CdcStage::Active();
}

int ha_duckdb::update_row(const uchar *old_row, const uchar *new_row)
{
  DBUG_ENTER("ha_duckdb::update_row");
  int ret= 0;
  THD *thd= ha_thd();
  bool changes_unique= false;
  if (!myduck::CdcStage::Active())
  {
    get_duckdb_context(thd)->inserted_keys().may_have_lost_rows();
    changes_unique= changes_unique_key(table, [&](Field *field) {
      return calc_field_difference(old_row, new_row, table, field);
    });
    if (changes_unique)
      get_duckdb_context(thd)->key_use()= {true, true, false};
  }

  /*
    The batch path writes the whole record[0] as the new row version, so
    a replicated UPDATE needs a complete after-image. Rows_log_event::
    do_apply_event() narrows write_set to the after-image columns; with a
    MINIMAL or NOBLOB master the missing columns would silently get
    defaults. Reject such events instead.
  */
  const int command= thd_sql_command(thd);
  if ((command == SQLCOM_REPLACE || command == SQLCOM_REPLACE_SELECT) &&
      !compare_record(table))
    DBUG_RETURN(HA_ERR_RECORD_IS_THE_SAME);

  if (myduck::thd_is_row_injection(thd) &&
      !bitmap_is_set_all(table->write_set))
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_DML_ERROR,
             "Replicated UPDATE lacks columns in the after-image; "
             "DuckDB tables require binlog_row_image=FULL on the master",
             "DuckDB");
    DBUG_RETURN(HA_DUCKDB_DML_ERROR);
  }

  ret= duckdb_register_trx(thd);
  if (ret)
    DBUG_RETURN(ret);

  if (myduck::CdcStage::Active())
    DBUG_RETURN(stage_row(RowEvent::UPDATE, old_row));
  ret= claim_applied_row(thd, false, changes_unique ? old_row : nullptr);
  if (ret)
    DBUG_RETURN(ret);

  myduck::BatchState batch_state;
  m_looks_for_padded_key= may_have_padded_key(thd);
  ret= get_batch_state(thd, false, table, &batch_state,
                       m_reports_duplicates || m_looks_for_padded_key ||
                           finds_row_of_event(thd, table) ||
                           /*
                             The end of the statement would find a taken key
                             only after the server has logged it
                           */
                           (has_savepoint(thd) &&
                            changes_key(old_row, new_row, table)));
  if (ret)
    DBUG_RETURN(ret);
  const longlong row_id= ambiguous_row_id();
  /* A changed row could look like one that is still to come */
  if (row_id == DMLConvertor::ALL_COLUMNS)
    DBUG_RETURN(refuse_without_row_id());

  compute_virtual_columns(table);
  if (batch_state == myduck::BatchState::NOT_IN_BATCH)
  {
    const auto rule= key_rule(thd, table->s->primary_key);
    ret= gives_taken_key(thd, old_row, new_row, table, rule);
    if (ret == HA_ERR_FOUND_DUPP_KEY)
      m_duplicate_key= table->s->primary_key;
    if (ret)
      DBUG_RETURN(ret);
    MY_BITMAP *write_set= table->write_set;
    if (update_modified_column_only &&
        calc_row_difference(old_row, new_row, table))
      table->write_set= &table->tmp_set;

    UpdateConvertor update_convertor(table, old_row, row_id);
    update_convertor.set_key_rule({rule.weights});
    ret= execute_dml(thd, &update_convertor);
    table->write_set= write_set;
    bitmap_clear_all(&table->tmp_set);
    if (ret == 0)
      srv_duckdb_status.duckdb_rows_update++;
  }
  else
  {
    auto *ctx= get_duckdb_context(thd);
    ret= ctx->append_row_update(table, row_id, old_row);
    if (ret == 0)
      srv_duckdb_status.duckdb_rows_update_in_batch++;
    else if (!thd->is_error())
    {
      UpdateConvertor update_convertor(table, old_row, row_id);
      update_convertor.set_key_rule({key_has_weights(thd)});
      ret= leave_batch(thd);
      if (!ret)
        ret= execute_dml(thd, &update_convertor);
      if (ret == 0)
        srv_duckdb_status.duckdb_rows_update++;
    }
  }

  if (ret == 0 && table->found_next_number_field &&
      bitmap_is_set(table->write_set,
                    table->found_next_number_field->field_index))
    note_given_id();
  if (ret == 0)
    add_to_key_filter(thd);
  DBUG_RETURN(ret);
}

/* Tables of an older version have another index, see pk_index_exprs() */
bool ha_duckdb::key_has_weights(THD *thd)
{
  int known= share->key_has_weights;
  if (known >= 0)
    return known;
  bool weights= false;
  if (table->s->primary_key != MAX_KEY)
  {
    const KEY &key= table->key_info[table->s->primary_key];
    for (uint i= 0; i < key.user_defined_key_parts; i++)
      weights|= has_weights_as_key(key.key_part[i].field);
  }
  if (weights)
  {
    DatabaseTableNames names(table->s->normalized_path.str);
    try
    {
      const std::string exprs=
          myduck::key_index(get_duckdb_context(thd)->get_connection(),
                            names.db_name, names.table_name);
      weights= exprs.empty() ||
               exprs.find("mariadb_text_key(") != std::string::npos;
    }
    catch (const std::exception &)
    {
      return true;
    }
  }
  share->key_has_weights= weights;
  return weights;
}

/*
  'a' and 'a ' are one key of a _bin collation with PAD SPACE, and two for
  DuckDB. A row needs a look into the table if its key or any key there ends
  with a space, which is rare.
*/
bool ha_duckdb::may_have_padded_key(THD *thd)
{
  if (table->s->primary_key == MAX_KEY || myduck::ignore_pk ||
      myduck::thd_is_row_injection(thd))
    return false;
  const KEY &key= table->key_info[table->s->primary_key];
  std::string padded;
  bool is_padded= false;
  for (uint i= 0; i < key.user_defined_key_parts; i++)
  {
    Field *field= key.key_part[i].field;
    if (!has_padded_key(field) || field->real_type() == MYSQL_TYPE_STRING)
      continue;
    StringBuffer<MAX_FIELD_WIDTH> buffer;
    const String *value= field->val_str(&buffer);
    is_padded|= value->length() && value->end()[-1] == ' ';
    padded+= (padded.empty() ? " WHERE " : " OR ") + std::string("ends_with(") +
             quote_duckdb_identifier(field->field_name.str,
                                     field->field_name.length) +
             ", ' ')";
  }
  if (padded.empty())
    return false;
  if (is_padded)
    share->has_padded_keys= 1;
  if (share->has_padded_keys < 0)
  {
    DatabaseTableNames names(table->s->normalized_path.str);
    auto result= myduck::duckdb_query(
        get_duckdb_context(thd)->get_connection(),
        "SELECT 1 FROM " + quote_duckdb_identifier(names.db_name) + "." +
            quote_duckdb_identifier(names.table_name) + padded + " LIMIT 1");
    auto chunk= result->HasError() ? nullptr : result->Fetch();
    share->has_padded_keys= chunk && chunk->size();
  }
  return share->has_padded_keys;
}

KeyRule ha_duckdb::key_rule(THD *thd, uint index)
{
  /* DuckDB has no index for the other keys */
  if (index != table->s->primary_key)
    return {true, true};
  return {key_has_weights(thd), m_looks_for_padded_key};
}

static bool has_key_in_duckdb(THD *thd, const TABLE *table)
{
  if (table->s->primary_key == MAX_KEY)
    return false;
  const std::string db(table->s->db.str, table->s->db.length);
  const std::string name(table->s->table_name.str, table->s->table_name.length);
  auto &con= get_duckdb_context(thd)->get_connection();
  try
  {
    return myduck::has_primary_key(con, db, name) ||
           !myduck::key_index(con, db, name).empty();
  }
  catch (const std::exception &)
  {
    return false;
  }
}

/**
  The row id, if rows of the table cannot be told apart by a primary key. The
  declared key does not count if DuckDB does not enforce it.
*/
longlong ha_duckdb::ambiguous_row_id()
{
  THD *thd= ha_thd();
  /* A row event of a table with a primary key does not read the row */
  if (m_row_id < 0 || (myduck::thd_is_row_injection(thd) &&
                       table->s->primary_key != MAX_KEY))
    return -1;
  /* A key can come (FOREIGN KEY child), which keeps row ids right */
  if (!share->has_enforced_key.load() && !m_looked_for_key)
  {
    share->has_enforced_key.store(has_key_in_duckdb(thd, table));
    m_looked_for_key= true;
  }
  if (share->has_enforced_key.load())
    return -1;
  return hides_row_id(table) ? DMLConvertor::ALL_COLUMNS : m_row_id;
}

int ha_duckdb::delete_row(const uchar *buf)
{
  DBUG_ENTER("ha_duckdb::delete_row");
  int ret= 0;
  THD *thd= ha_thd();
  if (myduck::CdcStage::Active())
  {
    if (!(ret= duckdb_register_trx(thd)))
      ret= stage_row(RowEvent::DELETE, nullptr);
    DBUG_RETURN(ret);
  }
  get_duckdb_context(thd)->inserted_keys().may_have_lost_rows();
  if (!m_reports_duplicates || m_duplicate_key != table->s->primary_key ||
      table->s->keys > 1)
    get_duckdb_context(thd)->key_use().frees= true;
  get_duckdb_context(thd)->key_use().needs_free= true;

  ret= duckdb_register_trx(thd);
  if (ret)
    DBUG_RETURN(ret);

  ret= claim_applied_row(thd, false);
  if (ret)
    DBUG_RETURN(ret);
  myduck::BatchState batch_state;
  const bool by_event= finds_row_of_event(thd, table);
  ret= get_batch_state(thd, false, table, &batch_state,
                       m_reports_duplicates || by_event);
  if (ret)
    DBUG_RETURN(ret);
  const longlong row_id= buf == table->record[0] ? ambiguous_row_id() : -1;
  /* An event deletes one of several equal rows */
  if (by_event && row_id == DMLConvertor::ALL_COLUMNS)
    DBUG_RETURN(refuse_without_row_id());

  if (batch_state == myduck::BatchState::NOT_IN_BATCH)
  {
    /* REPLACE deletes the row that find_duplicate() has read into record[1] */
    DeleteConvertor convertor(table, buf, row_id);
    convertor.set_key_rule({key_has_weights(thd)});
    ret= execute_dml(thd, &convertor, m_reports_duplicates);
    if (ret == 0)
      srv_duckdb_status.duckdb_rows_delete++;
  }
  else
  {
    auto *ctx= get_duckdb_context(thd);
    ret= ctx->append_row_delete(table, row_id);
    if (ret == 0)
      srv_duckdb_status.duckdb_rows_delete_in_batch++;
    else if (!thd->is_error())
    {
      DeleteConvertor convertor(table, buf, row_id);
      convertor.set_key_rule({key_has_weights(thd)});
      ret= leave_batch(thd);
      if (!ret)
        ret= execute_dml(thd, &convertor);
      if (ret == 0)
        srv_duckdb_status.duckdb_rows_delete++;
    }
  }

  DBUG_RETURN(ret);
}

/* ----- Index access: equality only, as a scan with the key as filter ----- */

int ha_duckdb::next_row_with_key(uchar *buf)
{
  int error;
  while (!(error= rnd_next(buf)))
    if (!key_cmp_if_same(table,
                         reinterpret_cast<const uchar *>(m_lookup_key.data()),
                         active_index, (uint) m_lookup_key.size()))
      break;
  return error;
}

int ha_duckdb::index_read_map(uchar *buf, const uchar *key,
                              key_part_map keypart_map,
                              enum ha_rkey_function find_flag)
{
  DBUG_ENTER("ha_duckdb::index_read_map");
  if (find_flag == HA_READ_KEY_EXACT && buf == table->record[1] &&
      m_duplicate && m_duplicate->key == active_index)
  {
    store_duplicate(buf);
    DBUG_RETURN(0);
  }
  if (find_flag != HA_READ_KEY_EXACT || !key || buf != table->record[0])
    DBUG_RETURN(HA_ERR_WRONG_COMMAND);

  const uint length= calculate_key_len(table, active_index, key, keypart_map);
  m_lookup_key.assign(reinterpret_cast<const char *>(key), length);
  key_restore(table->record[0], key, table->key_info + active_index, length);
  int error= start_scan(keypart_map);
  if (!error)
    error= next_row_with_key(buf);
  DBUG_RETURN(error == HA_ERR_END_OF_FILE ? HA_ERR_KEY_NOT_FOUND : error);
}

int ha_duckdb::index_next_same(uchar *buf, const uchar *, uint)
{
  DBUG_ENTER("ha_duckdb::index_next_same");
  if (!scan_state || buf != table->record[0])
    DBUG_RETURN(HA_ERR_WRONG_COMMAND);
  DBUG_RETURN(next_row_with_key(buf));
}

int ha_duckdb::index_end()
{
  DBUG_ENTER("ha_duckdb::index_end");
  if (scan_state)
    m_last_lookup_place= save_current_row();
  rnd_end();
  m_lookup_key.clear();
  DBUG_RETURN(0);
}

int ha_duckdb::index_next(uchar *buf)
{
  DBUG_ENTER("ha_duckdb::index_next");
  /* An event looks for its row among those with the same key */
  if (scan_state && buf == table->record[0] &&
      myduck::thd_is_row_injection(ha_thd()))
    DBUG_RETURN(next_row_with_key(buf));
  DBUG_RETURN(HA_ERR_WRONG_COMMAND);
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

void ha_duckdb::open_native_scan(
    duckdb::ClientContext &context, duckdb::DuckTransaction &transaction,
    NativeScan &scan, const duckdb::vector<duckdb::StorageIndex> &columns)
{
  auto &storage= *scan.storage;
  auto table_lock= transaction.SharedLockTable(*storage.GetDataTableInfo());
  storage.InitializeScan(context, transaction, scan.cursor, columns,
                         scan.filters.HasFilters() ? &scan.filters : nullptr);
  auto &row_groups= scan.cursor.table_state.row_groups;
  if (m_loaded_row_groups.lock() == row_groups)
    return;

  duckdb::TableScanState loader;
  storage.InitializeScan(context, transaction, loader, columns);
  const duckdb::TransactionData snapshot(transaction);
  for (auto &node : loader.table_state.row_groups->SegmentNodes())
  {
    node.GetNode().GetVisibleRowCount(snapshot, 0, 0);
    node.GetNode().InitializeScan(loader.table_state, node);
  }
  m_loaded_row_groups= row_groups;
}

static bool is_integer_field(const Field *field)
{
  switch (field->real_type())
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

static void add_key_filters(const TABLE *table, const KEY &key,
                            key_part_map lookup_parts,
                            const std::vector<Field *> &fields,
                            const duckdb::vector<duckdb::LogicalType> &types,
                            duckdb::TableFilterSet &filters)
{
  for (uint part= 0; part < key.user_defined_key_parts; part++)
  {
    Field *field= key.key_part[part].field;
    if (!(lookup_parts & ((key_part_map) 1 << part)) || field->is_null() ||
        !is_integer_field(field))
      continue;
    const auto column= std::find(fields.begin(), fields.end(), field);
    if (column == fields.end())
      continue;
    const size_t position= column - fields.begin();
    const duckdb::Value value=
        (field->is_unsigned()
             ? duckdb::Value::UBIGINT((ulonglong) field->val_int())
             : duckdb::Value::BIGINT(field->val_int()))
            .DefaultCastAs(types[position]);
    filters.PushFilter(
        duckdb::ProjectionIndex(position),
        duckdb::ExpressionFilter::CreateComparisonFilter(
            duckdb::ExpressionType::COMPARE_EQUAL, value));
  }
}

int ha_duckdb::rnd_init(bool scan)
{
  DBUG_ENTER("ha_duckdb::rnd_init");
  if (scan)
    DBUG_RETURN(start_scan(0));
  rnd_end();
  DBUG_RETURN(0);
}

int ha_duckdb::reset()
{
  DBUG_ENTER("ha_duckdb::reset");
  m_direct_statement.clear();
  m_direct_update.reset();
  m_direct_query.reset();
  m_direct_change.reset();
  m_is_changed_directly= m_is_direct= false;
  m_queried_rows.reset();
  m_row_id= -1;
  m_looked_for_key= false;
  m_in_bulk_insert= false;
  m_highest_written_id= 0;
  m_reports_duplicates= false;
  m_read_in_key_order= false;
  m_duplicate.reset();
  m_key_filter.reset();
  m_saved_rows.reset();
  m_last_lookup_place= duckdb::DConstants::INVALID_INDEX;
  DBUG_RETURN(0);
}

static std::string qualified_name(const TABLE *table)
{
  const DatabaseTableNames dt(table->s->normalized_path.str);
  return quote_duckdb_identifier(dt.db_name) + "." +
         quote_duckdb_identifier(dt.table_name);
}

/**
  The plans of MariaDB's queries are changed to calculate as it does. The
  statements that the engine writes say already what they mean.
*/
class AsWritten
{
public:
  explicit AsWritten(THD *thd)
      : m_config(duckdb::ClientConfig::GetConfig(
            *get_duckdb_context(thd)->get_connection().context))
  {
    if ((m_was_on= m_config.GetUserVariable(std::string(MARIADB_TZ_RULES_VAR),
                                            m_rules)))
      m_config.ResetUserVariable(MARIADB_TZ_RULES_VAR);
  }
  ~AsWritten()
  {
    if (m_was_on)
      m_config.SetUserVariable(MARIADB_TZ_RULES_VAR, m_rules);
  }
  AsWritten(const AsWritten &)= delete;

private:
  duckdb::ClientConfig &m_config;
  duckdb::Value m_rules;
  bool m_was_on= false;
};

static duckdb::unique_ptr<duckdb::QueryResult>
query_rows(THD *thd, const std::string &query)
{
  const AsWritten as_written(thd);
  auto result= myduck::duckdb_query(get_duckdb_context(thd)->get_connection(),
                                    query);
  if (result->HasError())
    result->ThrowError();
  return result;
}

/**
  The condition of an UPDATE or DELETE whose rows this handler looks for. The
  plan has what the optimizer made of it: in SELECT_LEX::where only the first part
  of a > 5 OR 1 = 1 is left, although all rows match.
*/
static Item *own_condition(THD *thd, const TABLE *table)
{
  const int command= thd_sql_command(thd);
  if ((command != SQLCOM_UPDATE && command != SQLCOM_DELETE) ||
      myduck::thd_is_row_injection(thd))
    return nullptr;
  SELECT_LEX *select= thd->lex->first_select_lex();
  /* ROWNUM() counts the rows that MariaDB has changed */
  if (select->with_rownum)
    return nullptr;
  const TABLE_LIST *target= select->table_list.first;
  while (target && target->view)
    target= target->merge_underlying_list;
  if (!target || target->table != table)
    return nullptr;
  Explain_query *explain= thd->lex->explain;
  const auto *plan= explain ? explain->get_upd_del_plan() : nullptr;
  return plan ? plan->where_cond : nullptr;
}

/** The condition of the statement as far as DuckDB can check it, or empty */
std::string ha_duckdb::matching_rows()
{
  THD *thd= ha_thd();
  Item *condition= own_condition(thd, table);
  if (!condition || !condition->fixed() || hides_row_id(table))
    return {};
  return myduck::build_duckdb_condition(thd, table, condition,
                                        key_has_weights(thd))
      .sql;
}

/** How many rows to read by their row ids at a time */
static size_t rows_in_slice(const TABLE *table)
{
  static const size_t SLICE_BYTES= 16 << 20, SLICE_ROWS= 10000,
                      SLICE_ROWS_WITH_BLOBS= 100;
  return table->s->blob_fields
             ? SLICE_ROWS_WITH_BLOBS
             : std::min<size_t>(SLICE_ROWS,
                                SLICE_BYTES / table->s->reclength + 1);
}

/*
  UPDATE t SET id= id - 1 works in the order of the keys only, if each row is
  written before the next one is read. That is the order of InnoDB.
*/
static bool changes_keys_one_by_one(THD *thd, const TABLE *table)
{
  const int command= thd_sql_command(thd);
  if ((command != SQLCOM_UPDATE && command != SQLCOM_UPDATE_MULTI) ||
      table->s->primary_key == MAX_KEY || hides_row_id(table) ||
      (dml_in_batch && !thd->lex->ignore && !has_savepoint(thd)))
    return false;
  const KEY &key= table->key_info[table->s->primary_key];
  List_iterator_fast<Item> items(thd->lex->first_select_lex()->item_list);
  while (Item *item= items++)
  {
    item= item->real_item();
    if (item->type() != Item::FIELD_ITEM)
      continue;
    const Field *field= static_cast<Item_field *>(item)->field;
    for (uint i= 0; i < key.user_defined_key_parts; i++)
      if (field == key.key_part[i].field)
        return true;
  }
  return false;
}

static void append_row_ids(duckdb::DataChunk &chunk, std::vector<int64_t> &ids)
{
  duckdb::UnifiedVectorFormat format;
  chunk.data[0].ToUnifiedFormat(format);
  const auto *values= duckdb::UnifiedVectorFormat::GetData<int64_t>(format);
  for (size_t i= 0; i < chunk.size(); i++)
    ids.push_back(values[format.sel->get_index(i)]);
}

/** Let the scan read the rows that can match in the order of the primary key */
void ha_duckdb::read_in_key_order(NativeScan &scan)
{
  const KEY &key= table->key_info[table->s->primary_key];
  for (uint i= 0; i < key.user_defined_key_parts; i++)
    scan.order+= (i ? ", " : " ORDER BY ") + key_order(key.key_part[i].field) +
                 (key.key_part[i].key_part_flag & HA_REVERSE_SORT ? " DESC"
                                                                  : "");
  const std::string where= matching_rows();
  auto ids= query_rows(ha_thd(), "SELECT rowid FROM " + qualified_name(table) +
                                     (where.empty() ? "" : " WHERE " + where) +
                                     scan.order);
  while (auto part= ids->Fetch())
  {
    if (!part->size())
      break;
    append_row_ids(*part, scan.row_ids);
  }
  scan.rows_at_a_time= rows_in_slice(table);
  scan.filtered= true;
}

/**
  Let DuckDB find the rows that can satisfy the condition, so that MariaDB does
  not have to read the whole table to change a few of them.
*/
void ha_duckdb::find_matching_rows(NativeScan &scan)
{
  THD *thd= ha_thd();
  /* A join reads its inner tables again and again, but does not change them */
  if (!m_read_in_key_order && changes_keys_one_by_one(thd, table))
  {
    m_read_in_key_order= true;
    read_in_key_order(scan);
    return;
  }
  if (m_queried_rows)
  {
    scan.row_ids= std::move(*m_queried_rows);
    m_queried_rows.reset();
    use_row_ids(scan);
    return;
  }
  const std::string where= matching_rows();
  if (where.empty())
    return;

  static const uint64_t MANY_ROWS= 20000000;
  const std::string from= " FROM " + qualified_name(table) + " WHERE " + where;
  const auto counted= query_rows(thd, "SELECT count(*)" + from)->Fetch();
  const uint64_t count= counted->GetValue(0, 0).GetValue<uint64_t>();
  if (count <= MANY_ROWS)
    read_by_row_ids(scan, count, "SELECT rowid" + from);
}

/** Let the scan read only the rows that the query finds */
void ha_duckdb::read_by_row_ids(NativeScan &scan, uint64_t count,
                                const std::string &query)
{
  auto ids= query_rows(ha_thd(), query);
  scan.row_ids.reserve(count);
  while (auto part= ids->Fetch())
  {
    if (!part->size())
      break;
    append_row_ids(*part, scan.row_ids);
  }
  use_row_ids(scan);
}

void ha_duckdb::use_row_ids(NativeScan &scan)
{
  static const uint64_t FEW_ROWS= 100000;
  if (scan.row_ids.size() <= FEW_ROWS &&
      scan.row_ids.size() * 20 <= scan.storage->GetTotalRows())
    scan.rows_at_a_time= rows_in_slice(table);
  std::sort(scan.row_ids.begin(), scan.row_ids.end());
  scan.filtered= true;
}

/*
  The largest integer that an item can give, or infinity if it may be an error in
  DuckDB
*/
static double largest_integer(Item *item)
{
  static const double ERROR= std::numeric_limits<double>::infinity();
  item= item->real_item();
  if (item->result_type() == ROW_RESULT)
  {
    if (item->type() == Item::SUBSELECT_ITEM)
      return ERROR;
    for (uint i= 0; i < item->cols(); i++)
      if (largest_integer(item->element_index(i)) == ERROR)
        return ERROR;
    return 1;
  }
  if (item->const_item())
    return item->is_expensive()                   ? ERROR
           : item->result_type() == STRING_RESULT ? 0
                                                  : std::fabs(item->val_real());
  if (item->type() == Item::COND_ITEM)
  {
    List_iterator_fast<Item> items(
        *static_cast<Item_cond *>(item)->argument_list());
    while (Item *part= items++)
      if (largest_integer(part) == ERROR)
        return ERROR;
    return 1;
  }
  double largest= 0;
  if (item->result_type() == INT_RESULT)
    switch (item->field_type())
    {
    case MYSQL_TYPE_LONGLONG:
      largest= std::ldexp(1.0, 63 + item->unsigned_flag);
      break;
    case MYSQL_TYPE_TINY:
    case MYSQL_TYPE_SHORT:
    case MYSQL_TYPE_YEAR:
      largest= 65536;
      break;
    default:
      largest= std::ldexp(1.0, 32);
    }
  if (item->type() == Item::SUBSELECT_ITEM)
    return ERROR;
  if (item->type() != Item::FUNC_ITEM)
    return largest;
  auto *function= static_cast<Item_func *>(item);
  const char *name= function->func_name();
  double sum= 0, product= 1;
  for (uint i= 0; i < function->argument_count(); i++)
  {
    const double part= largest_integer(function->arguments()[i]);
    if (part == ERROR)
      return ERROR;
    sum+= part;
    product*= part;
  }
  for (const char *other : {"exp", "pow", "cot"})
    if (!strcmp(name, other))
      return ERROR;
  /* A date that is too far away, and -9223372036854775808 */
  if (const auto *add= dynamic_cast<Item_date_add_interval *>(function))
    return largest_integer(add->arguments()[1]) > 65536 ? ERROR : 0;
  if (!strcmp(name, "abs") && largest > 9.2e18)
    return ERROR;
  const bool multiplies= !strcmp(name, "*");
  if (item->result_type() == DECIMAL_RESULT && function->argument_count() == 2 &&
      (multiplies || !strcmp(name, "+") || !strcmp(name, "-")))
  {
    Item **arguments= function->arguments();
    const uint a= arguments[0]->decimal_precision(),
               b= arguments[1]->decimal_precision();
    if ((multiplies ? a + b : std::max(a, b) + 1) > 38)
      return ERROR;
  }
  if (item->result_type() != INT_RESULT ||
      (!multiplies && strcmp(name, "+") && strcmp(name, "-")))
    return std::min(largest, std::ldexp(1.0, 62));
  const double result= multiplies ? product : sum;
  return result < 9.2e18 && !item->unsigned_flag ? result : ERROR;
}

/**
  An error in DuckDB ends the transaction with all its changes, MariaDB only the
  statement
*/
static bool may_lose_changes(THD *thd, Item *condition, List<Item> &values)
{
  auto *ctx= get_duckdb_context(thd);
  if (!ctx->has_transaction() || ctx->is_first_statement() ||
      (!ctx->has_buffered_rows() && !ctx->changes_data()))
    return false;
  bool found= condition && std::isinf(largest_integer(condition));
  List_iterator_fast<Item> items(values);
  while (Item *value= items++)
    found|= std::isinf(largest_integer(value));
  return found;
}

/**
  The same for a condition that has no exact counterpart in DuckDB, if a SELECT
  with it could run there
*/
int ha_duckdb::query_matching_rows()
{
  THD *thd= ha_thd();
  Item *condition= own_condition(thd, table);
  if (m_queried_rows || !condition || !condition->fixed() ||
      hides_row_id(table) || changes_keys_one_by_one(thd, table))
    return 0;
  const auto built= myduck::build_duckdb_condition(thd, table, condition,
                                                   key_has_weights(thd));
  DmlQuery query;
  List<Item> values;
  if ((built.exact && !built.sql.empty()) ||
      may_lose_changes(thd, condition, values) ||
      prepare_dml_query(thd, table, condition, values, {}, query))
    return 0;
  auto rows= std::make_unique<std::vector<int64_t>>();
  const int ret= run_dml_query(
      query, query.rows->row_ids(),
      [&](duckdb::DataChunk &chunk) { append_row_ids(chunk, *rows); }, nullptr);
  if (!ret)
    m_queried_rows= std::move(rows);
  return ret == HA_ERR_WRONG_COMMAND ? 0 : ret;
}

/**
  Let DuckDB look for the row that an event changes in a table without a primary
  key. The server compares all its columns then.
*/
void ha_duckdb::find_row_of_event(NativeScan &scan)
{
  FindRowConvertor convertor(table);
  if (!convertor.compares_a_column() || hides_row_id(table))
    return;
  std::string query= convertor.translate();
  if (convertor.compares_all_columns())
    query+= " LIMIT 1";
  read_by_row_ids(scan, 1, query);
  if (!scan.row_ids.empty())
    return;
  scan.filtered= false;
  scan.rows_at_a_time= 0;
}

int ha_duckdb::start_scan(key_part_map lookup_parts)
{
  DBUG_ENTER("ha_duckdb::start_scan");
  rnd_end();
  m_last_lookup_place= duckdb::DConstants::INVALID_INDEX;
  m_row_id= -1;
  THD *thd= ha_thd();
  std::string schema_name;
  std::string table_name;

  if (table && table->s)
  {
    schema_name.assign(table->s->db.str, table->s->db.length);
    table_name.assign(table->s->table_name.str, table->s->table_name.length);
  }
  else
    DBUG_RETURN(HA_ERR_INTERNAL_ERROR);

  int ret= duckdb_register_trx(thd);
  if (!ret && !lookup_parts && !m_is_direct &&
      !finds_row_of_event(thd, table))
    ret= query_matching_rows();
  /* That may have ended the transaction */
  if (!ret)
    ret= duckdb_register_trx(thd);
  if (!ret)
    ret= see_earlier_transactions(thd);
  if (ret)
    DBUG_RETURN(ret);

  auto *ctx= get_duckdb_context(thd);
  std::string error_msg;
  if (ctx->flush_appenders(error_msg))
  {
    report_duckdb_error(current_thd, error_msg,
                        HA_DUCKDB_APPEND_ERROR);
    DBUG_RETURN(HA_DUCKDB_APPEND_ERROR);
  }

  try
  {
    auto &context= *ctx->get_connection().context;
    context.RunFunctionInTransaction([&]() {
      auto &entry= duckdb::Catalog::GetEntry<duckdb::TableCatalogEntry>(
          context, duckdb::QualifiedName(duckdb::Identifier::InvalidCatalog(),
                                         duckdb::Identifier(schema_name),
                                         duckdb::Identifier(table_name)));
      auto scan= std::make_unique<NativeScan>();
      scan->storage= entry.GetStorage().shared_from_this();
      auto &transaction= duckdb::DuckTransaction::Get(
          context, scan->storage->GetAttached());
      duckdb::vector<duckdb::StorageIndex> columns;
      duckdb::vector<duckdb::LogicalType> types;
      for (Field **field= table->field; *field; ++field)
      {
        if ((*field)->invisible >= INVISIBLE_SYSTEM)
          continue;
        auto &column= entry.GetColumn(duckdb::Identifier(std::string(
            (*field)->field_name.str, (*field)->field_name.length)));
        columns.emplace_back(column.StorageOid());
        types.push_back(column.Type());
        scan->fields.push_back(*field);
      }
      columns.emplace_back(duckdb::COLUMN_IDENTIFIER_ROW_ID);
      types.push_back(duckdb::LogicalType::ROW_TYPE);
      /*
        A checkpoint can move rows and give them other row ids. As the DELETE
        of DuckDB does, stop that until the transaction ends.
      */
      if (table->reginfo.lock_type >= TL_FIRST_WRITE)
        transaction.SetModifications(
            duckdb::DatabaseModificationType::DELETE_DATA);
      auto chunk= std::make_unique<duckdb::DataChunk>();
      chunk->Initialize(context, types);
      if (lookup_parts)
        add_key_filters(table, table->key_info[active_index], lookup_parts,
                        scan->fields, types, scan->filters);
      open_native_scan(context, transaction, *scan, columns);
      current_chunk= std::move(chunk);
      scan_state= std::move(scan);
    });
    if (!lookup_parts && finds_row_of_event(thd, table))
      find_row_of_event(*scan_state);
    else if (!lookup_parts && !m_is_direct)
      find_matching_rows(*scan_state);
  }
  catch (std::exception &e)
  {
    rnd_end();
    report_duckdb_error(thd, duckdb::ErrorData(e).Message());
    DBUG_RETURN(HA_ERR_INTERNAL_ERROR);
  }
  catch (...)
  {
    rnd_end();
    report_duckdb_error(thd, "unknown exception");
    DBUG_RETURN(HA_ERR_INTERNAL_ERROR);
  }
  ctx->warn_select_fallback(thd);

  for (auto *field= table->field; *field; ++field)
    bitmap_set_bit(table->write_set, (*field)->field_index);

  DBUG_RETURN(0);
}

int ha_duckdb::rnd_end()
{
  DBUG_ENTER("ha_duckdb::rnd_end");
  current_chunk.reset();
  scan_state.reset();
  current_row_index= 0;
  DBUG_RETURN(0);
}

/** A stored value is no error, even if sql_mode refuses to write it now */
class KeepsStoredValues
{
public:
  explicit KeepsStoredValues(THD *thd)
      : m_thd(thd), m_mode(thd->variables.sql_mode),
        m_check(thd->count_cuted_fields), m_abort(thd->abort_on_warning)
  {
    thd->variables.sql_mode= (m_mode | MODE_INVALID_DATES) &
                             ~(MODE_NO_ZERO_DATE | MODE_NO_ZERO_IN_DATE |
                               MODE_STRICT_TRANS_TABLES |
                               MODE_STRICT_ALL_TABLES);
    thd->count_cuted_fields= CHECK_FIELD_IGNORE;
    thd->abort_on_warning= false;
  }
  ~KeepsStoredValues()
  {
    m_thd->variables.sql_mode= m_mode;
    m_thd->count_cuted_fields= m_check;
    m_thd->abort_on_warning= m_abort;
  }
  KeepsStoredValues(const KeepsStoredValues &)= delete;
  KeepsStoredValues &operator=(const KeepsStoredValues &)= delete;

private:
  THD *m_thd;
  const sql_mode_t m_mode;
  const enum_check_fields m_check;
  const bool m_abort;
};

void ha_duckdb::store_row(const duckdb::DataChunk &chunk, size_t row,
                          const std::vector<Field *> &fields, uchar *buf)
{
  const KeepsStoredValues keeps(ha_thd());
  /* The server compares the unused NULL bits too when it looks for a row */
  if (table->s->null_bytes && table->null_flags)
    memcpy(table->null_flags, table->s->default_values, table->s->null_bytes);
  /* store the fields of a tuple */
  for (size_t col_idx= 0; col_idx < fields.size(); ++col_idx)
  {
    store_duckdb_vector_in_mysql_format(fields[col_idx], chunk.data[col_idx],
                                        row, ha_thd());
  }

  /*
    The record holds pointers into the fields' own buffers. UPDATE stores the
    new text there, so the text of the row that was read moves out of the way.
  */
  m_read_blobs.resize(table->s->blob_fields);
  for (uint i= 0; i < table->s->blob_fields; i++)
    static_cast<Field_blob *>(table->field[table->s->blob_field[i]])
        ->swap(m_read_blobs[i], false);

  /* update NULL field tag */
  if (table->s->null_bytes > 0)
  {
    if (table->null_flags)
      memcpy(buf, table->null_flags, table->s->null_bytes);
    else
      memset(buf, 0, table->s->null_bytes);
  }
}

bool ha_duckdb::fetch_matching_rows(NativeScan &scan)
{
  for (;;)
  {
    if (scan.matches)
    {
      auto chunk= scan.matches->Fetch();
      if (chunk && chunk->size())
      {
        current_chunk= std::move(chunk);
        return true;
      }
    }
    if (scan.rows_read == scan.row_ids.size())
      return false;
    const size_t end=
        std::min(scan.rows_read + scan.rows_at_a_time, scan.row_ids.size());
    std::string columns, ids;
    for (const Field *field : scan.fields)
      columns+= quote_duckdb_identifier(std::string(
                    field->field_name.str, field->field_name.length)) +
                ", ";
    for (; scan.rows_read < end; scan.rows_read++)
      ids+= (ids.empty() ? "" : ",") +
            std::to_string(scan.row_ids[scan.rows_read]);
    scan.matches= query_rows(ha_thd(), "SELECT " + columns + "rowid FROM " +
                                           qualified_name(table) +
                                           " WHERE rowid IN (" + ids + ")" +
                                           scan.order);
  }
}

/** @return false at the end of the table */
bool ha_duckdb::fetch_chunk()
{
  current_row_index= 0;
  if (scan_state->rows_at_a_time)
    return fetch_matching_rows(*scan_state);
  auto &context= *get_duckdb_context(ha_thd())->get_connection().context;
  context.RunFunctionInTransaction([&]() {
    current_chunk->Reset();
    auto &transaction= duckdb::DuckTransaction::Get(
        context, scan_state->storage->GetAttached());
    scan_state->storage->Scan(transaction, *current_chunk, scan_state->cursor);
  });
  return current_chunk->size() != 0;
}

int ha_duckdb::rnd_next(uchar *buf)
{
  DBUG_ENTER("ha_duckdb::rnd_next");
  THD *thd= ha_thd();

  if (!scan_state)
    DBUG_RETURN(HA_ERR_INTERNAL_ERROR);

  if (thd_killed(thd))
  {
    rnd_end();
    report_duckdb_error(thd, "Query interrupted");
    DBUG_RETURN(HA_ERR_INTERNAL_ERROR);
  }

  try
  {
    longlong row_id;
    do
    {
      if (current_row_index >= current_chunk->size())
      {
        if (!fetch_chunk())
          DBUG_RETURN(HA_ERR_END_OF_FILE);
        current_chunk->Flatten();
      }
      row_id= duckdb::FlatVector::GetData<int64_t>(
          current_chunk->data[scan_state->fields.size()])[current_row_index++];
    } while (scan_state->filtered && !scan_state->rows_at_a_time &&
             !std::binary_search(scan_state->row_ids.begin(),
                                 scan_state->row_ids.end(), row_id));

    memset(buf, 0, table->s->reclength);
    store_row(*current_chunk, current_row_index - 1, scan_state->fields, buf);
    m_row_id= row_id;
  }
  catch (std::exception &e)
  {
    rnd_end();
    report_duckdb_error(thd, duckdb::ErrorData(e).Message());
    DBUG_RETURN(HA_ERR_INTERNAL_ERROR);
  }
  catch (...)
  {
    rnd_end();
    report_duckdb_error(thd, "unknown exception");
    DBUG_RETURN(HA_ERR_INTERNAL_ERROR);
  }

  DBUG_RETURN(0);
}

/*
  UPDATE of several tables: a kept row does not show what the statement changed
  through another alias of the table, and with ORDER BY the server reads columns
  of the other tables after their scans have ended.
*/
static bool updates_joined_rows_wrongly(THD *thd, const TABLE *table)
{
  if (thd->lex->sql_command != SQLCOM_UPDATE_MULTI)
    return false;
  const SELECT_LEX *select= thd->lex->first_select_lex();
  if (select->order_list.elements || select->limit_params.explicit_limit)
    return true;
  for (const TABLE *other= thd->open_tables; other; other= other->next)
    if (other != table && other->s == table->s &&
        other->reginfo.lock_type >= TL_FIRST_WRITE)
      return true;
  return false;
}

/*
  A checkpoint can move rows, so a row id is no address. The rows that the
  server wants to see again are kept until the end of the statement instead.
  The row id only tells whether a row was kept already.
*/
ulonglong ha_duckdb::save_current_row()
{
  if (!scan_state || !current_row_index)
    return duckdb::DConstants::INVALID_INDEX;
  try
  {
    const size_t row= current_row_index - 1;
    const size_t row_id_column= scan_state->fields.size();
    if (!m_saved_rows)
    {
      auto &context=
          *get_duckdb_context(ha_thd())->get_connection().context;
      m_saved_rows=
          std::make_unique<SavedRows>(context, current_chunk->GetTypes());
      m_saved_rows->fields= scan_state->fields;
    }
    auto &saved= *m_saved_rows;
    const auto &tree= scan_state->cursor.table_state.row_groups;
    if (saved.tree != tree)
    {
      saved.places.clear();
      saved.tree= tree;
    }
    const auto place= saved.places.try_emplace(
        current_chunk->GetValue(row_id_column, row).GetValue<int64_t>(),
        saved.rows.Count());
    if (place.second)
    {
      duckdb::SelectionVector selection(1);
      selection.set_index(0, row);
      duckdb::DataChunk kept;
      kept.InitializeEmpty(current_chunk->GetTypes());
      kept.Slice(*current_chunk, selection, 1);
      saved.rows.Append(kept);
      const duckdb::idx_t chunk= place.first->second / STANDARD_VECTOR_SIZE;
      saved.loaded[chunk % saved.loaded.size()].index=
          duckdb::DConstants::INVALID_INDEX;
    }
    return place.first->second;
  }
  catch (std::exception &e)
  {
    report_duckdb_error(ha_thd(), duckdb::ErrorData(e).Message());
    return duckdb::DConstants::INVALID_INDEX;
  }
}

void ha_duckdb::position(const uchar *)
{
  DBUG_ENTER("ha_duckdb::position");
  int8store(ref, scan_state ? save_current_row() : m_last_lookup_place);
  DBUG_VOID_RETURN;
}

int ha_duckdb::rnd_pos(uchar *buf, uchar *pos)
{
  DBUG_ENTER("ha_duckdb::rnd_pos");
  const duckdb::idx_t place= uint8korr(pos);
  if (!m_saved_rows || place >= m_saved_rows->rows.Count() ||
      updates_joined_rows_wrongly(ha_thd(), table))
    DBUG_RETURN(HA_ERR_WRONG_COMMAND);
  auto &saved= *m_saved_rows;
  try
  {
    const duckdb::idx_t chunk= place / STANDARD_VECTOR_SIZE;
    auto &loaded= saved.loaded[chunk % saved.loaded.size()];
    if (loaded.index != chunk)
    {
      if (!loaded.rows.ColumnCount())
        saved.rows.InitializeScanChunk(loaded.rows);
      saved.rows.FetchChunk(chunk, loaded.rows);
      loaded.index= chunk;
    }
    memset(buf, 0, table->s->reclength);
    for (Field **field= table->field; *field; ++field)
      bitmap_set_bit(table->write_set, (*field)->field_index);
    store_row(loaded.rows, place % STANDARD_VECTOR_SIZE, saved.fields, buf);
    m_last_lookup_place= place;
    m_row_id= loaded.rows
                  .GetValue(saved.fields.size(), place % STANDARD_VECTOR_SIZE)
                  .GetValue<int64_t>();
  }
  catch (std::exception &e)
  {
    report_duckdb_error(ha_thd(), duckdb::ErrorData(e).Message());
    DBUG_RETURN(HA_ERR_INTERNAL_ERROR);
  }
  DBUG_RETURN(0);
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
  THD *thd= ha_thd();
  if (!myduck::thd_is_replication_applier(thd) &&
      !myduck::thd_is_binlog_row_injection(thd))
    DBUG_RETURN(HA_ERR_WRONG_COMMAND);
  DBUG_RETURN(0);
}

int ha_duckdb::info(uint flag)
{
  DBUG_ENTER("ha_duckdb::info");
  if (flag & HA_STATUS_ERRKEY)
    errkey= m_duplicate_key;
  if ((flag & HA_STATUS_AUTO) && table->found_next_number_field)
    stats.auto_increment_value= next_id();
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

static bool writes_other_duckdb_tables(THD *thd, const TABLE *created)
{
  for (const TABLE *table= thd->open_tables; table; table= table->next)
    if (table != created && table->file->ht == duckdb_hton &&
        table->reginfo.lock_type >= TL_FIRST_WRITE)
      return true;
  return false;
}

static int commit_created_rows(THD *thd, const TABLE *created)
{
  if (!creates_with_rows(thd) || thd->is_error() || thd->killed ||
      writes_other_duckdb_tables(thd, created))
    return 0;
  auto *ctx= get_duckdb_context(thd);
  std::string error_msg;
  if (!duckdb_transaction_invalid(thd))
  {
    if (!ctx->flush_appenders(error_msg) && !commit_ddl(thd, error_msg))
    {
      const DatabaseTableNames dt(created->s->normalized_path.str);
      if (dt.table_name[0] != '#')
        myduck::note_replaced_table(dt.db_name, dt.table_name);
      return 0;
    }
    report_duckdb_error(current_thd, error_msg,
                        HA_DUCKDB_APPEND_ERROR);
  }
  return HA_DUCKDB_APPEND_ERROR;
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
    ctx->set_in_copy_ddl(false);
    if (table->found_next_number_field)
      return_ids(ctx->get_connection());
    DBUG_RETURN(commit_created_rows(thd, table));
  case HA_EXTRA_ABORT_COPY:
    ctx->set_in_copy_ddl(false);
    break;
  case HA_EXTRA_IGNORE_DUP_KEY:
    m_reports_duplicates= !myduck::thd_is_row_injection(thd) &&
                          !myduck::CdcStage::Active();
    break;
  case HA_EXTRA_NO_IGNORE_DUP_KEY:
    m_reports_duplicates= false;
    m_key_filter.reset();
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
  get_duckdb_context(thd)->inserted_keys().may_have_lost_rows();
  /* DELETE has to report how many rows there were */
  if (thd_sql_command(thd) == SQLCOM_DELETE)
    DBUG_RETURN(HA_ERR_WRONG_COMMAND);

  ret= duckdb_register_trx(thd);
  if (ret)
    DBUG_RETURN(ret);

  auto *ctx= get_duckdb_context(thd);

  /* Discard any pending batch rows for this table */
  DatabaseTableNames dt(table->s->normalized_path.str);
  myduck::CdcStage::RetainBreak(dt.db_name, dt.table_name);
  ctx->delete_appender(dt.db_name, dt.table_name);

  /* Execute DELETE FROM "schema"."table" */
  std::string query= "DELETE FROM " + quote_duckdb_identifier(dt.db_name) +
                     "." + quote_duckdb_identifier(dt.table_name);

  auto query_result= myduck::duckdb_query(ctx->get_connection(), query);
  if (query_result->HasError())
  {
    report_duckdb_error(current_thd, query_result->GetError(),
                        HA_DUCKDB_DML_ERROR);
    DBUG_RETURN(HA_DUCKDB_DML_ERROR);
  }

  ctx->statement_wrote();
  DBUG_RETURN(0);
}

const COND *ha_duckdb::cond_push(const COND *condition)
{
  DBUG_ENTER("ha_duckdb::cond_push");
  m_pushed_condition= const_cast<COND *>(condition);
  DBUG_RETURN(NULL);
}

void ha_duckdb::cond_pop()
{
  m_pushed_condition= nullptr;
}

int ha_duckdb::info_push(uint info_type, void *info)
{
  if (info_type == INFO_KIND_UPDATE_VALUES)
    m_update_values= static_cast<List<Item> *>(info);
  return 0;
}

/** Whether MariaDB has to do an UPDATE or DELETE row by row in any case */
static bool needs_row_by_row(THD *thd, const TABLE *table)
{
  const SELECT_LEX *select= thd->lex->first_select_lex();
  if (thd->lex->ignore || thd->lex->has_returning() ||
      select->limit_params.explicit_limit || select->with_rownum ||
      table->versioned())
    return true;
  /* Without LIMIT the order has no meaning, but it can have side effects */
  for (const ORDER *order= select->order_list.first; order; order= order->next)
    if ((*order->item)->real_item()->type() != Item::FIELD_ITEM)
      return true;
#if MYSQL_VERSION_ID >= 110200
  /* An ALTER that copies the table now learns of changes row by row */
  if (table->s->online_alter_binlog)
    return true;
#endif
  for (const TABLE_LIST *used= thd->lex->query_tables; used;
       used= used->next_global)
    if (used->effective_with_check || used->has_period())
      return true;
  return false;
}

/** @return true if DuckDB cannot check the condition as an expression */
bool ha_duckdb::build_direct_condition(Item *condition, std::string &where)
{
  if (!condition)
    return false;
  const auto built= myduck::build_duckdb_condition(ha_thd(), table, condition,
                                                   key_has_weights(ha_thd()));
  if (built.sql.empty() || !built.exact)
    return true;
  where= " WHERE " + built.sql;
  return false;
}

/**
  Run a statement and give its rows to @p use_chunk.
  @param conflict  receives the error, unreported, if another transaction has
                   changed one of the rows
*/
static int
run_direct_dml(THD *thd, const std::string &query,
               const std::function<void(duckdb::DataChunk &)> &use_chunk,
               std::string *conflict= nullptr)
{
  const AsWritten as_written(thd);
  int ret= duckdb_register_trx(thd);
  if (ret)
    return ret;
  auto *ctx= get_duckdb_context(thd);
  std::string error;
  if (ctx->flush_appenders(error))
  {
    report_duckdb_error(current_thd, error,
                        HA_DUCKDB_APPEND_ERROR);
    return HA_DUCKDB_APPEND_ERROR;
  }
  auto result= myduck::duckdb_query(ctx->get_connection(), query);
  if (result->HasError())
    error= result->GetError();
  else
  {
    try
    {
      while (auto chunk= result->Fetch())
      {
        if (!chunk->size())
          break;
        use_chunk(*chunk);
      }
      return 0;
    }
    catch (const std::exception &e)
    {
      error= duckdb::ErrorData(e).Message();
    }
  }
  if (conflict && error.find("Error: Conflict on ") != std::string::npos)
    *conflict= error;
  else
    report_duckdb_error(thd, error, HA_DUCKDB_DML_ERROR);
  return HA_DUCKDB_DML_ERROR;
}

static int run_direct_dml(THD *thd, const std::string &query, ha_rows &count,
                          std::string *conflict)
{
  return run_direct_dml(
      thd, query,
      [&](duckdb::DataChunk &chunk) {
        count= chunk.GetValue(0, 0).GetValue<uint64_t>();
      },
      conflict);
}

/**
  Run a direct UPDATE or DELETE. If it is the whole transaction and another one
  has changed its rows, it starts again with what is committed then: at first
  at once, for the other transaction may have ended, then each time one ends.

  @param attempt  called with whether it is a repetition and where to leave the
                  text of a conflict
*/
static int
repeat_after_conflicts(THD *thd,
                       const std::function<int(bool, std::string *)> &attempt)
{
  auto *ctx= get_duckdb_context(thd);
  const bool can_repeat=
      !thd_test_options(thd, OPTION_NOT_AUTOCOMMIT | OPTION_BEGIN) &&
      !thd->in_sub_stmt;
  const auto end= std::chrono::steady_clock::now() +
                  std::chrono::seconds(myduck::get_thd_lock_wait_timeout(thd));
  using Clock= std::chrono::steady_clock;
  static constexpr Clock::duration SHORTEST_PAUSE= std::chrono::milliseconds(10),
                                   LONGEST_PAUSE= std::chrono::seconds(10);
  Clock::duration pause{0};
  for (uint tries= 0;; tries++)
  {
    std::string conflict, error;
    const auto started= Clock::now();
    const uint64_t ended= myduck::ended_transactions.count();
    const int ret= attempt(tries > 0, &conflict);
    if (conflict.empty())
      return ret;
    if (can_repeat && std::chrono::steady_clock::now() < end &&
        !ctx->duckdb_trans_rollback(error, false))
    {
      /*
        Another waiting statement can have been in the way, which nobody hears
        of. So it also starts again after a pause, of a different length each
        time, for two such statements not to meet again.
      */
      pause= std::min(LONGEST_PAUSE,
                      std::max({SHORTEST_PAUSE, 2 * pause,
                                2 * (Clock::now() - started)}));
      const auto again=
          Clock::now() +
          std::chrono::duration_cast<Clock::duration>(
              pause * (0.5 + my_rnd(&thd->rand)));
      /* Transactions on other tables end all the time */
      const auto earliest= Clock::now() + 4 * (Clock::now() - started);
      while (tries && !thd->killed && Clock::now() < std::min(again, end) &&
             (Clock::now() < earliest ||
              myduck::ended_transactions.count() == ended))
        myduck::ended_transactions.wait(myduck::ended_transactions.count(),
                                        std::chrono::milliseconds(20));
      if (myduck::ended_transactions.count() != ended)
        pause= Clock::duration::zero();
      if (!thd->killed)
        continue;
    }
    report_duckdb_error(thd, conflict, HA_DUCKDB_DML_ERROR);
    return ret;
  }
}

/** For ROLLBACK TO SAVEPOINT, see DuckdbThdContext::save_rows() */
static int save_direct_rows(THD *thd, const TABLE *table,
                            const std::string &where)
{
  if (int error= begin_undoable_statement(thd))
    return error;
  auto *ctx= get_duckdb_context(thd);
  if (!ctx->savepoints().are_set())
    return 0;
  ctx->start_statement();
  std::string error;
  if (!ctx->flush_appenders(error) && !ctx->save_rows(table, {{}, {}, {}, true, where, false, {}}, error))
    return 0;
  report_duckdb_error(thd, error, HA_DUCKDB_DML_ERROR);
  return HA_DUCKDB_DML_ERROR;
}

static int flush_before_direct_change(THD *thd)
{
  std::string error;
  if (!get_duckdb_context(thd)->flush_appenders(error))
    return 0;
  report_duckdb_error(thd, error, HA_DUCKDB_APPEND_ERROR);
  return HA_DUCKDB_APPEND_ERROR;
}

/**
  Run a statement on the rows that a query of an UPDATE or DELETE finds.
  @return HA_ERR_WRONG_COMMAND if MariaDB would give a warning or an error. Then
          it has to read the rows itself.
*/
int ha_duckdb::run_dml_query(
    const DmlQuery &query, duckdb::unique_ptr<duckdb::SQLStatement> statement,
    const std::function<void(duckdb::DataChunk &)> &use_chunk,
    std::string *conflict)
{
  THD *thd= ha_thd();
  if (int ret= duckdb_register_trx(thd))
    return ret;
  auto *ctx= get_duckdb_context(thd);
  if (int ret= flush_before_direct_change(thd))
    return ret;
  const bool only_reads=
      statement->type == duckdb::StatementType::SELECT_STATEMENT;
  std::string error, undo_error;
  bool has_warnings;
  const bool failed= run_dml_statement(thd, query, std::move(statement),
                                       use_chunk, has_warnings, error);
  if ((failed || has_warnings) &&
      myduck::duckdb_log_options & LOG_DUCKDB_QUERY)
    sql_print_information("DuckDB: MariaDB reads the rows (%s)",
                          failed ? error.c_str() : "it would give a warning");
  if (!failed)
    return only_reads && has_warnings ? HA_ERR_WRONG_COMMAND : 0;
  if (conflict && error.find("Error: Conflict on ") != std::string::npos)
  {
    *conflict= error;
    return HA_DUCKDB_DML_ERROR;
  }
  if (only_reads && !thd->killed &&
      (!ctx->duckdb_trans_invalidated() ||
       (!ctx->undo_statement(undo_error) && !ctx->duckdb_trans_invalidated())))
    return HA_ERR_WRONG_COMMAND;
  report_duckdb_error(thd, error, HA_DUCKDB_DML_ERROR);
  return HA_DUCKDB_DML_ERROR;
}

static std::string list_row_ids(const duckdb::Value &ids, size_t &count)
{
  std::string list;
  count= 0;
  if (!ids.IsNull())
    for (const auto &id : duckdb::ListValue::GetChildren(ids))
    {
      count++;
      list+= (list.empty() ? "" : ",") + id.ToString();
    }
  return list;
}

/* A few rows are changed by row id, so that DuckDB looks for them only once */
static const size_t FEW_CHANGES= 1000;

/**
  Look for the rows of a direct UPDATE or DELETE as a SELECT does, and make the
  statement that changes them
*/
int ha_duckdb::find_queried_rows(std::string *conflict)
{
  DBUG_ENTER("ha_duckdb::find_queried_rows");
  THD *thd= ha_thd();
  const auto *update= m_direct_update.get();
  auto call= [](const std::string &filter) {
    return filter.empty() ? "" : " FILTER (WHERE " + filter + ")";
  };
  const std::string misfits= update ? update->misfits : "";
  std::string sql= "SELECT count(*), count(*)" +
                   call(misfits.empty() ? "false" : misfits) + ", count(*)" +
                   call(update ? update->changed : "") + ", min(rowid, " + std::to_string(FEW_CHANGES + 1) + ")" +
                   call(update ? update->changed : "");
  /* DuckDB has to calculate every value, for its errors and warnings */
  for (size_t i= 0; update && i < update->is_asked.size(); i++)
    if (update->is_asked[i])
      sql+= ", bit_xor(hash(\"" + myduck::dml_value_name(i) + "\"))";
  ha_rows misfit_rows= 0, all_changes= 0;
  size_t changed_rows= 0;
  std::string changed_ids;
  if (int ret= duckdb_register_trx(thd))
    DBUG_RETURN(ret);
  try
  {
    get_duckdb_context(thd)->keep_row_ids();
    if (int ret= run_dml_query(
            *m_direct_query, m_direct_query->rows->query(sql + " FROM rows"),
            [&](duckdb::DataChunk &chunk) {
              m_direct_found_rows= chunk.GetValue(0, 0).GetValue<uint64_t>();
              misfit_rows= chunk.GetValue(1, 0).GetValue<uint64_t>();
              all_changes= chunk.GetValue(2, 0).GetValue<uint64_t>();
              changed_ids= list_row_ids(chunk.GetValue(3, 0), changed_rows);
            },
            conflict))
      DBUG_RETURN(ret);
    if (!misfit_rows && update && !update->violations.empty())
      if (int ret= run_dml_query(
              *m_direct_query,
              m_direct_query->rows->query(
                  "SELECT count(*) FROM (SELECT * REPLACE (" +
                  update->replaced + ") FROM rows) WHERE " +
                  update->violations),
              [&](duckdb::DataChunk &chunk) {
                misfit_rows= chunk.GetValue(0, 0).GetValue<uint64_t>();
              },
              conflict))
        DBUG_RETURN(ret);
    if (misfit_rows)
      DBUG_RETURN(HA_ERR_WRONG_COMMAND);
    m_direct_change.reset();
    if (!changed_rows)
      DBUG_RETURN(0);
    const bool by_row_id= changed_rows <= FEW_CHANGES;
    m_direct_where= by_row_id ? " WHERE rowid IN (" + changed_ids + ")" : "";
    const std::string condition=
        by_row_id ? m_direct_where
        : update && all_changes < m_direct_found_rows
            ? " WHERE " + update->changed
            : "";
    m_direct_change= m_direct_query->rows->change(
        (update ? "UPDATE t SET " + update->set : "DELETE FROM t") + condition,
        !by_row_id);
    if (!myduck::duckdb_can_bind(thd, *m_direct_change))
      DBUG_RETURN(HA_ERR_WRONG_COMMAND);
  }
  catch (const std::exception &e)
  {
    report_duckdb_error(thd, duckdb::ErrorData(e).Message(),
                        HA_DUCKDB_DML_ERROR);
    DBUG_RETURN(HA_DUCKDB_DML_ERROR);
  }
  DBUG_RETURN(0);
}

/** For ROLLBACK TO SAVEPOINT, which can only use SQL for these rows */
int ha_duckdb::save_queried_rows()
{
  THD *thd= ha_thd();
  static const std::string ROWS= "temp.main.\"#mdb_rows\"";
  if (int error= begin_undoable_statement(thd))
    return error;
  if (!get_duckdb_context(thd)->savepoints().are_set())
    return 0;
  if (!m_direct_where.empty())
    return save_direct_rows(thd, table, m_direct_where);
  try
  {
    if (int ret= run_dml_query(
            *m_direct_query,
            m_direct_query->rows->row_ids_into(
                "CREATE OR REPLACE TEMPORARY TABLE " + ROWS),
            [](duckdb::DataChunk &) {}, nullptr))
      return ret;
  }
  catch (const std::exception &e)
  {
    report_duckdb_error(thd, duckdb::ErrorData(e).Message(),
                        HA_DUCKDB_DML_ERROR);
    return HA_DUCKDB_DML_ERROR;
  }
  const int ret= save_direct_rows(
      thd, table, " WHERE rowid IN (SELECT rowid FROM " + ROWS + ")");
  myduck::duckdb_query(get_duckdb_context(thd)->get_connection(),
                       "DROP TABLE IF EXISTS " + ROWS);
  return ret;
}

/** DuckDB would count this as a change and write its log at COMMIT */
static int undo_without_changes(THD *thd)
{
  std::string error;
  if (thd->in_sub_stmt ||
      thd_test_options(thd, OPTION_NOT_AUTOCOMMIT | OPTION_BEGIN) ||
      !get_duckdb_context(thd)->undo_statement(error))
    return 0;
  report_duckdb_error(thd, error, HA_DUCKDB_DML_ERROR);
  return HA_DUCKDB_DML_ERROR;
}

/** What other statements of the transaction have to know */
void ha_duckdb::note_direct_change()
{
  auto *ctx= get_duckdb_context(ha_thd());
  const bool deletes= !m_direct_update;
  if (deletes || changes_unique_key(table, [&](const Field *field) {
        return field->vcol_info ||
               bitmap_is_set(table->write_set, field->field_index);
      }))
  {
    ctx->key_use()= {true, true, false};
    if (!deletes)
      ctx->key_filters().erase(table->s->normalized_path.str);
  }
  ctx->inserted_keys().may_have_lost_rows();
}

static bool has_foreign_key(THD *thd, const TABLE *table)
{
  const DatabaseTableNames names(table->s->normalized_path.str);
  auto &context= *get_duckdb_context(thd)->get_connection().context;
  bool found= true;
  context.RunFunctionInTransaction([&]() {
    const auto &constraints=
        duckdb::Catalog::GetEntry<duckdb::TableCatalogEntry>(
            context, duckdb::QualifiedName(
                         duckdb::Identifier::InvalidCatalog(),
                         duckdb::Identifier(names.db_name),
                         duckdb::Identifier(names.table_name)))
            .GetConstraints();
    found= std::any_of(constraints.begin(), constraints.end(),
                       [](const auto &constraint) {
                         return constraint->type ==
                                duckdb::ConstraintType::FOREIGN_KEY;
                       });
  });
  return found;
}

/**
  Whether an UPDATE or DELETE can run before it is known if MariaDB would give a
  warning or an error: only a statement that DuckDB can undo alone. An UPDATE
  writes the rows that do not change, too, which a FOREIGN KEY could refuse.
*/
bool ha_duckdb::can_change_in_one_pass()
{
  THD *thd= ha_thd();
  return !thd->lex->describe && !thd->in_sub_stmt && !has_savepoint(thd) &&
         get_duckdb_context(thd)->is_first_statement() &&
         (!m_direct_update || (m_direct_update->violations.empty() &&
                               !has_foreign_key(thd, table)));
}

/**
  Change the rows at once.
  @return HA_ERR_WRONG_COMMAND if that is undone, for MariaDB has to do it row by
          row
*/
int ha_duckdb::change_in_one_pass()
{
  DBUG_ENTER("ha_duckdb::change_in_one_pass");
  THD *thd= ha_thd();
  auto *ctx= get_duckdb_context(thd);
  auto &context= *ctx->get_connection().context;
  const bool counts_columns= m_direct_update && m_names_one_row &&
                             !m_direct_update->one_row_set.empty();
  const bool counts_text= m_direct_update && m_direct_update->constant_text &&
                          !m_direct_query && !m_names_one_row;
  const std::string sql=
      !m_direct_update
          ? ""
          : "SET " + (counts_columns ? m_direct_update->one_row_set
                      : counts_text  ? m_direct_update->set
                                     : m_direct_update->counting_set);
  bool has_warnings= false;
  const int ret= repeat_after_conflicts(
      thd, [&](bool, std::string *conflict) {
        if (int ret= duckdb_register_trx(thd))
          return ret;
        if (int ret= flush_before_direct_change(thd))
          return ret;
        note_direct_change();
        myduck::take_counted_changes(context);
        myduck::take_noted_warning(context);
        std::string error;
        auto use_chunk= [&](duckdb::DataChunk &chunk) {
          m_direct_found_rows= chunk.GetValue(0, 0).GetValue<uint64_t>();
        };
        bool failed;
        std::optional<myduck::CountTextChanges> text;
        if (counts_text)
          text.emplace(context);
        if (m_direct_query)
          failed= run_dml_statement(
              thd, *m_direct_query,
              m_direct_query->rows->change(
                  m_direct_update ? "UPDATE t " + sql : "DELETE FROM t", true),
              use_chunk, has_warnings, error);
        else
        {
          const AsWritten as_written(thd);
          auto result= myduck::duckdb_query(
              ctx->get_connection(), "UPDATE " + qualified_name(table) + " " +
                                         sql + m_direct_condition);
          if (result->HasError())
            error= result->GetError();
          else if (auto chunk= result->Fetch())
            use_chunk(*chunk);
          failed= !error.empty();
          has_warnings= myduck::take_noted_warning(context);
        }
        m_direct_changed_rows= myduck::take_counted_changes(context);
        if (text && !failed)
          m_direct_changed_rows= text->changes(m_direct_found_rows, has_warnings);
        else if (m_direct_update && m_direct_update->changes_every_row)
          m_direct_changed_rows= m_direct_found_rows;
        else if (counts_columns)
          m_direct_changed_rows=
              std::min(m_direct_changed_rows, m_direct_found_rows);
        text.reset();
        if (!failed && !has_warnings)
          return 0;
        if (error.find("Error: Conflict on ") != std::string::npos)
        {
          *conflict= error;
          return HA_DUCKDB_DML_ERROR;
        }
        ctx->statement_wrote();
        if (thd->killed)
        {
          report_duckdb_error(thd, error, HA_DUCKDB_DML_ERROR);
          return HA_DUCKDB_DML_ERROR;
        }
        if (myduck::duckdb_log_options & LOG_DUCKDB_QUERY)
          sql_print_information("DuckDB: MariaDB reads the rows (%s)",
                                failed ? error.c_str()
                                       : "it would give a warning");
        if (!ctx->undo_statement(error))
          return HA_ERR_WRONG_COMMAND;
        report_duckdb_error(thd, error, HA_DUCKDB_DML_ERROR);
        return HA_DUCKDB_DML_ERROR;
      });
  if (ret)
    DBUG_RETURN(ret);
  if (!m_direct_update)
    m_direct_changed_rows= m_direct_found_rows;
  m_is_changed_directly= true;
  ctx->statement_wrote();
  DBUG_RETURN(m_direct_changed_rows ? 0 : undo_without_changes(thd));
}

bool ha_duckdb::can_change_one_row()
{
  THD *thd= ha_thd();
  return m_names_one_row && m_direct_update->violations.empty() &&
         !thd->lex->describe && !thd->in_sub_stmt && !has_savepoint(thd);
}

/** Whether an UPDATE has WHERE key = constant for the whole primary key */
bool ha_duckdb::names_one_row(Item *condition)
{
  if (m_direct_query || !condition || !has_checked_primary_key(ha_thd()))
    return false;
  const KEY &key= table->key_info[table->s->primary_key];
  std::set<const Field *> found;
  auto look_at= [&](Item *item) {
    if (item->type() != Item::FUNC_ITEM ||
        static_cast<Item_func *>(item)->functype() != Item_func::EQ_FUNC)
      return;
    Item **arguments= static_cast<Item_func *>(item)->arguments();
    for (uint i= 0; i < 2; i++)
    {
      Item *column= arguments[i]->real_item();
      if (column->type() == Item::FIELD_ITEM && arguments[1 - i]->const_item())
        found.insert(static_cast<Item_field *>(column)->field);
    }
  };
  if (condition->type() == Item::COND_ITEM &&
      static_cast<Item_cond *>(condition)->functype() ==
          Item_func::COND_AND_FUNC)
  {
    List_iterator_fast<Item> items(
        *static_cast<Item_cond *>(condition)->argument_list());
    while (Item *item= items++)
      look_at(item);
  }
  else
    look_at(condition);
  for (uint i= 0; i < key.user_defined_key_parts; i++)
    if (!found.count(key.key_part[i].field))
      return false;
  return true;
}

/**
  Change one row later in a transaction, where DuckDB cannot undo a statement: a
  row whose new value does not fit stays as it is, and MariaDB changes it.
*/
int ha_duckdb::change_one_row()
{
  DBUG_ENTER("ha_duckdb::change_one_row");
  THD *thd= ha_thd();
  auto *ctx= get_duckdb_context(thd);
  auto &context= *ctx->get_connection().context;
  const std::string condition= m_direct_condition.substr(strlen(" WHERE ")),
                    misfits= m_direct_update->misfits;
  /*
    A FOREIGN KEY could refuse a row that does not change. CASE: DuckDB can
    calculate the parts of AND in any order.
  */
  const std::string update= "UPDATE " + qualified_name(table) + " SET ";
  const bool stores=
      !m_direct_update->storing_set.empty() && !has_foreign_key(thd, table);
  const std::string sql=
      stores ? update + m_direct_update->storing_set + m_direct_condition
             : update + m_direct_update->set +
      " WHERE " + condition + " AND CASE WHEN " + condition +
      " THEN " MARIADB_TAKES "(" + m_direct_update->changed + ", " +
      (misfits.empty() ? "false" : misfits) + ") ELSE false END";
  note_direct_change();
  myduck::take_counted_changes(context);
  myduck::take_counted_rows(context);
  myduck::take_noted_warning(context);
  ha_rows count= 0;
  if (int ret= run_direct_dml(thd, sql, count, nullptr))
    DBUG_RETURN(ret);
  m_direct_changed_rows= myduck::take_counted_changes(context);
  m_direct_found_rows= myduck::take_counted_rows(context);
  if (count)
    ctx->statement_wrote();
  if (myduck::take_noted_warning(context))
  {
    if (!m_direct_changed_rows)
      DBUG_RETURN(HA_ERR_WRONG_COMMAND);
    /* Several rows with one key, of the time of duckdb_ignore_pk */
    thd->mark_transaction_to_rollback(true);
    report_duckdb_error(thd, "several rows have the same primary key",
                        HA_DUCKDB_DML_ERROR);
    DBUG_RETURN(HA_DUCKDB_DML_ERROR);
  }
  m_is_changed_directly= true;
  DBUG_RETURN(0);
}

int ha_duckdb::direct_delete_rows_init()
{
  const int ret= prepare_direct_delete();
  m_is_direct= !ret;
  return ret;
}

int ha_duckdb::prepare_direct_delete()
{
  DBUG_ENTER("ha_duckdb::prepare_direct_delete");
  THD *thd= ha_thd();
  Item *condition= m_pushed_condition;
  m_pushed_condition= nullptr;
  if (needs_row_by_row(thd, table))
    DBUG_RETURN(HA_ERR_WRONG_COMMAND);
  m_direct_query.reset();
  m_direct_update.reset();
  std::string where;
  if (!build_direct_condition(condition, where))
  {
    m_direct_statement= "DELETE FROM " + qualified_name(table) + where;
    m_direct_where= where;
    DBUG_RETURN(0);
  }
  auto query= std::make_unique<DmlQuery>();
  List<Item> values;
  if (hides_row_id(table) || may_lose_changes(thd, condition, values) ||
      prepare_dml_query(thd, table, condition, values, {}, *query))
    DBUG_RETURN(HA_ERR_WRONG_COMMAND);
  m_direct_query= std::move(query);
  if (int ret= duckdb_register_trx(thd))
    DBUG_RETURN(ret);
  DBUG_RETURN(can_change_in_one_pass() ? change_in_one_pass()
                                       : find_queried_rows(nullptr));
}

/** One attempt of repeat_after_conflicts() to change or delete the rows */
int ha_duckdb::change_directly(bool again, ha_rows &count, std::string *conflict)
{
  THD *thd= ha_thd();
  const std::string last_conflict= m_direct_conflict;
  int ret= 0;
  if (again && (m_direct_query || m_direct_update))
  {
    ret= m_direct_update ? find_updated_rows(conflict)
                         : find_queried_rows(conflict);
    /* MariaDB would have to go on row by row now */
    if (ret == HA_ERR_WRONG_COMMAND)
      report_duckdb_error(thd, last_conflict, HA_DUCKDB_DML_ERROR);
    if (ret)
      return ret;
  }
  count= 0;
  if (m_direct_change)
  {
    auto change= m_direct_change->Copy();
    ret= run_dml_query(
        *m_direct_query, std::move(change),
        [&](duckdb::DataChunk &chunk) {
          count= chunk.GetValue(0, 0).GetValue<uint64_t>();
        },
        conflict);
  }
  else if (!m_direct_statement.empty())
    ret= run_direct_dml(thd, m_direct_statement, count, conflict);
  m_direct_conflict= *conflict;
  return ret;
}

int ha_duckdb::direct_delete_rows(ha_rows *delete_rows)
{
  DBUG_ENTER("ha_duckdb::direct_delete_rows");
  THD *thd= ha_thd();
  if (m_is_changed_directly)
  {
    *delete_rows= m_direct_changed_rows;
    srv_duckdb_status.duckdb_rows_delete+= *delete_rows;
    DBUG_RETURN(0);
  }
  note_direct_change();
  *delete_rows= 0;
  if (int ret= duckdb_register_trx(thd))
    DBUG_RETURN(ret);
  if (m_direct_query && !m_direct_change)
    DBUG_RETURN(0);
  if (int ret= m_direct_query ? save_queried_rows()
                              : save_direct_rows(thd, table, m_direct_where))
    DBUG_RETURN(ret);
  if (int ret= repeat_after_conflicts(
          thd, [&](bool again, std::string *conflict) {
            return change_directly(again, *delete_rows, conflict);
          }))
    DBUG_RETURN(ret);
  get_duckdb_context(thd)->statement_wrote();
  if (!*delete_rows)
    if (int ret= undo_without_changes(thd))
      DBUG_RETURN(ret);
  srv_duckdb_status.duckdb_rows_delete+= *delete_rows;
  DBUG_RETURN(0);
}

int ha_duckdb::direct_update_rows_init(List<Item> *update_fields)
{
  const int ret= prepare_direct_update(update_fields);
  m_is_direct= !ret;
  return ret;
}

int ha_duckdb::prepare_direct_update(List<Item> *update_fields)
{
  DBUG_ENTER("ha_duckdb::prepare_direct_update");
  THD *thd= ha_thd();
  List<Item> *values= m_update_values;
  Item *condition= m_pushed_condition;
  m_update_values= nullptr;
  m_pushed_condition= nullptr;
  m_direct_query.reset();
  if (!values || needs_row_by_row(thd, table))
    DBUG_RETURN(HA_ERR_WRONG_COMMAND);
  auto update= std::make_unique<myduck::DuckdbAssignments>();
  const bool can_ask= !hides_row_id(table);
  std::string where;
  bool needs_query= build_direct_condition(condition, where);
  if ((needs_query && !can_ask) ||
      myduck::build_duckdb_assignments(thd, table, *update_fields, *values,
                                       can_ask, nullptr, *update))
    DBUG_RETURN(HA_ERR_WRONG_COMMAND);
  List<Item> asked;
  List_iterator_fast<Item> items(*values);
  for (const bool is_asked : update->is_asked)
  {
    Item *value= items++;
    if (is_asked && asked.push_back(value, thd->mem_root))
      DBUG_RETURN(HA_ERR_OUT_OF_MEM);
  }
  needs_query|= asked.elements > 0;
  if (needs_query)
  {
    auto query= std::make_unique<DmlQuery>();
    if (may_lose_changes(thd, condition, asked) ||
        prepare_dml_query(thd, table, condition, asked, update->is_asked,
                          *query))
      DBUG_RETURN(HA_ERR_WRONG_COMMAND);
    /* DuckDB calculates such quotients as DOUBLE */
    if (update->reads_row && query->bound.decimals.double_quotients)
      DBUG_RETURN(HA_ERR_WRONG_COMMAND);
    if (asked.elements)
    {
      *update= {};
      if (myduck::build_duckdb_assignments(thd, table, *update_fields, *values,
                                           true, &query->bound.types, *update))
        DBUG_RETURN(HA_ERR_WRONG_COMMAND);
    }
    m_direct_query= std::move(query);
  }
  m_direct_update= std::move(update);
  m_direct_condition= where;
  m_names_one_row= names_one_row(condition);
  if (int ret= duckdb_register_trx(thd))
    DBUG_RETURN(ret);
  DBUG_RETURN(can_change_in_one_pass()        ? change_in_one_pass()
              : can_change_one_row() ? change_one_row()
                                              : find_updated_rows(nullptr));
}

/** Count the rows of an UPDATE and write the statement that changes them */
int ha_duckdb::find_updated_rows(std::string *conflict)
{
  DBUG_ENTER("ha_duckdb::find_updated_rows");
  THD *thd= ha_thd();
  const auto &update= *m_direct_update;
  if (m_direct_query)
    DBUG_RETURN(find_queried_rows(conflict));
  const std::string &where= m_direct_condition,
                    misfits= update.misfits.empty() ? "false" : update.misfits,
                    &changed= update.changed;
  const std::string from= " FROM " + qualified_name(table) + where;
  const std::string statement=
      "UPDATE " + qualified_name(table) + " SET " + update.set;

  /* MariaDB reports the matching rows as well as the changed ones */
  const bool by_row_id= !hides_row_id(table);
  if (int ret= duckdb_register_trx(thd))
    DBUG_RETURN(ret);
  if (by_row_id)
  {
    try
    {
      get_duckdb_context(thd)->keep_row_ids();
    }
    catch (const std::exception &e)
    {
      report_duckdb_error(current_thd, duckdb::ErrorData(e).Message(),
                          HA_DUCKDB_DML_ERROR);
      DBUG_RETURN(HA_DUCKDB_DML_ERROR);
    }
  }
  ha_rows misfit_rows= 0, all_changes= 0;
  size_t changed_rows= 0;
  std::string changed_ids;
  const std::string row_ids=
      by_row_id ? "min(rowid, " + std::to_string(FEW_CHANGES + 1) +
                      ") FILTER (WHERE " + changed + ")"
                : "NULL";
  if (int ret= run_direct_dml(
          thd,
          "SELECT count(*), count(*) FILTER (WHERE " + misfits +
              "), count(*) FILTER (WHERE " + changed + "), " + row_ids + from,
          [&](duckdb::DataChunk &chunk) {
            m_direct_found_rows= chunk.GetValue(0, 0).GetValue<uint64_t>();
            misfit_rows= chunk.GetValue(1, 0).GetValue<uint64_t>();
            all_changes= chunk.GetValue(2, 0).GetValue<uint64_t>();
            changed_ids= list_row_ids(chunk.GetValue(3, 0), changed_rows);
          },
          conflict))
    DBUG_RETURN(ret);
  if (misfit_rows)
    DBUG_RETURN(HA_ERR_WRONG_COMMAND);
  if (!update.violations.empty())
  {
    if (int ret= run_direct_dml(
            thd,
            "SELECT count(*) FROM (SELECT * REPLACE (" + update.replaced + ")" +
                (by_row_id ? ", rowid" : "") + from + ") WHERE " +
                update.violations,
            misfit_rows, conflict))
      DBUG_RETURN(ret);
    if (misfit_rows)
      DBUG_RETURN(HA_ERR_WRONG_COMMAND);
  }
  m_direct_statement.clear();
  if (!all_changes)
    DBUG_RETURN(0);
  if (by_row_id && changed_rows <= FEW_CHANGES)
    m_direct_where= (changed_rows == 1 ? " WHERE rowid = ("
                                       : " WHERE rowid IN (") +
                    changed_ids + ")";
  else if (all_changes == m_direct_found_rows)
    m_direct_where= where;
  else
    m_direct_where= (where.empty() ? " WHERE " : where + " AND ") + changed;
  m_direct_statement= statement + m_direct_where;
  DBUG_RETURN(0);
}

int ha_duckdb::direct_update_rows(ha_rows *update_rows, ha_rows *found_rows)
{
  DBUG_ENTER("ha_duckdb::direct_update_rows");
  THD *thd= ha_thd();
  if (m_is_changed_directly)
  {
    *update_rows= m_direct_changed_rows;
    *found_rows= m_direct_found_rows;
    srv_duckdb_status.duckdb_rows_update+= *update_rows;
    DBUG_RETURN(0);
  }
  note_direct_change();
  *update_rows= 0;
  if (m_direct_change || !m_direct_statement.empty())
    if (int ret= m_direct_change ? save_queried_rows()
                                 : save_direct_rows(thd, table, m_direct_where))
      DBUG_RETURN(ret);
  const int ret= repeat_after_conflicts(
      thd, [&](bool again, std::string *conflict) {
        return change_directly(again, *update_rows, conflict);
      });
  *found_rows= m_direct_found_rows;
  if (ret || (!m_direct_change && m_direct_statement.empty()))
    DBUG_RETURN(ret);
  get_duckdb_context(thd)->statement_wrote();
  if (!*update_rows)
    if (const int undo_ret= undo_without_changes(thd))
      DBUG_RETURN(undo_ret);
  srv_duckdb_status.duckdb_rows_update+= *update_rows;
  DBUG_RETURN(0);
}

/*
  DuckDB has no row locks. The type of the lock does not tell: a SELECT under
  LOCK TABLES ... WRITE, or one whose function writes, has the one of a write.
*/
static bool is_locking_select(THD *thd, const TABLE *table)
{
  switch (thd_sql_command(thd))
  {
  case SQLCOM_SELECT:
    if (table->reginfo.lock_type == TL_READ_WITH_SHARED_LOCKS)
      return true;
    break;
  case SQLCOM_SET_OPTION:
  case SQLCOM_DO:
  case SQLCOM_END:
    break;
  default:
    return false;
  }
  auto locks= [](const st_select_lex *select) {
    return select && (select->select_lock == st_select_lex::FOR_UPDATE ||
                      select->select_lock == st_select_lex::IN_SHARE_MODE);
  };
  TABLE_LIST *used= table->pos_in_table_list;
  return used && (locks(used->select_lex) || locks(used->top_table()->select_lex));
}

/*
  The server calls start_stmt(), not external_lock(), for each statement
  under LOCK TABLES and for sub-statements of stored functions and triggers.
  Without registering here DuckDB would not take part in the transaction:
  its read-write mark would be dropped and a commit could lose the changes
  silently, see duckdb_transaction_invalid().
*/
int ha_duckdb::start_stmt(THD *thd, thr_lock_type lock_type)
{
  DBUG_ENTER("ha_duckdb::start_stmt");
  if (is_locking_select(thd, table))
  {
    my_error(ER_NOT_SUPPORTED_YET, MYF(0), "locking SELECT");
    DBUG_RETURN(HA_ERR_WRONG_COMMAND);
  }
  /* DuckDB does not support XA transactions. Reject DML early. */
  if (myduck::reject_xa_if_active(thd))
    DBUG_RETURN(HA_ERR_WRONG_COMMAND);
  DBUG_RETURN(register_table(thd, table, lock_type >= TL_FIRST_WRITE));
}

int ha_duckdb::external_lock(THD *thd, int lock_type)
{
  DBUG_ENTER("ha_duckdb::external_lock");
  if (lock_type != F_UNLCK)
  {
    if (is_locking_select(thd, table))
    {
      my_error(ER_NOT_SUPPORTED_YET, MYF(0), "locking SELECT");
      DBUG_RETURN(HA_ERR_WRONG_COMMAND);
    }

    /* DuckDB does not support XA transactions. Reject DML early. */
    if (myduck::reject_xa_if_active(thd))
      DBUG_RETURN(HA_ERR_WRONG_COMMAND);

    int ret= register_table(thd, table, lock_type == F_WRLCK);
    if (ret)
      DBUG_RETURN(ret);
  }
  DBUG_RETURN(0);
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

/*
  Names of databases and tables compare as the server compares them: with
  lower_case_table_names=0 the case matters, so `parent` and `PARENT` are two
  tables. DuckDB compares names without case, so a lookup in DuckDB must
  compare the exact name, or it finds a table the server did not mean.
*/
static bool same_name(const std::string &a, const std::string &b)
{
  return lower_case_table_names ? strcasecmp(a.c_str(), b.c_str()) == 0
                                : a == b;
}

/* SQL literal of a database or table name, as the server stores it. */
static std::string duckdb_name_literal(std::string name)
{
  if (lower_case_table_names)
    for (auto &c : name)
      c= my_tolower(system_charset_info, c);
  return duckdb_string_literal(name.data(), name.size());
}

static void report_add_foreign_key_unsupported()
{
  my_printf_error(ER_ALTER_OPERATION_NOT_SUPPORTED,
                  "ALTER TABLE ADD FOREIGN KEY operation not supported",
                  MYF(0));
}

/**
  Key expressions of the unique index that stands in for the primary key of
  a table (see pk_index_exprs() in ddl_convertor.h); left empty if the table
  has no such index.
  @return true on error, which is reported
*/
static bool get_pk_index_exprs(duckdb::Connection &con,
                               const std::string &schema_name,
                               const std::string &table_name,
                               std::string &exprs)
{
  try
  {
    exprs= myduck::key_index(con, schema_name, table_name);
    return false;
  }
  catch (const std::exception &e)
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC,
             duckdb::ErrorData(e).Message().c_str(), "DuckDB");
    return true;
  }
}

/* Run a query returning one row of BIGINTs, report an error on failure. */
static bool duckdb_query_counts(THD *thd, const std::string &query,
                                std::vector<int64_t> *counts)
{
  auto *ctx= get_duckdb_context(thd);
  if (!ctx || !ctx->has_connection())
  {
    push_duckdb_query_error("DuckDB connection is not available");
    return true;
  }
  auto res= myduck::duckdb_query(ctx->get_connection(), query);
  if (res->HasError())
  {
    push_duckdb_query_error(res->GetError());
    return true;
  }
  try
  {
    auto chunk= res->Fetch();
    if (!chunk || !chunk->size() || chunk->ColumnCount() < counts->size())
    {
      my_printf_error(ER_GET_ERRMSG, "DuckDB: unexpected empty result of '%s'",
                      MYF(0), query.c_str());
      return true;
    }
    for (size_t i= 0; i < counts->size(); i++)
    {
      auto val= chunk->GetValue(i, 0);
      (*counts)[i]= val.IsNull() ? 0 : val.GetValue<int64_t>();
    }
    return false;
  }
  catch (const std::exception &e)
  {
    push_duckdb_query_error(e.what());
    return true;
  }
  catch (...)
  {
    push_duckdb_query_error("unknown exception");
    return true;
  }
}

/*
  Count the FOREIGN KEYs in which db.table is the child (as_child) or the
  referenced parent. A child listed in children_excluded, as a (db, name)
  pair, does not count: it is dropped earlier in the same DROP TABLE.
  @return true on error.
*/
static bool duckdb_fk_count(THD *thd, const std::string &db,
                            const std::string &table, bool as_child,
                            const std::vector<std::pair<std::string,
                                                        std::string>>
                                &children_excluded,
                            int64_t *count)
{
  std::string q= "SELECT count(*) FROM duckdb_constraints() WHERE "
                 "constraint_type='FOREIGN KEY' AND lower(schema_name)=" +
                 duckdb_lower_literal(db) + " AND " +
                 (as_child ? "lower(table_name)=" : "lower(referenced_table)=") +
                 duckdb_lower_literal(table);
  for (const auto &c : children_excluded)
    q+= " AND NOT (lower(schema_name)=" + duckdb_lower_literal(c.first) +
        " AND lower(table_name)=" + duckdb_lower_literal(c.second) + ")";
  std::vector<int64_t> counts(1);
  if (duckdb_query_counts(thd, q, &counts))
    return true;
  *count= counts[0];
  return false;
}

/* See the forward declaration above get_batch_state(). */
static bool table_in_foreign_key(THD *thd, TABLE *table, bool *in_fk)
{
  auto &cache= get_duckdb_context(thd)->fk_tables();
  /* The number of a table is cheap to compare, and this runs for every row */
  std::pair<ulonglong, std::string> key;
  if (table->s->tmp_table == NO_TMP_TABLE && table->s->table_map_id)
    key.first= table->s->table_map_id;
  else
    key.second= std::string(table->s->db.str, table->s->db.length) + "." +
                std::string(table->s->table_name.str,
                            table->s->table_name.length);
  auto it= cache.find(key);
  if (it != cache.end())
  {
    *in_fk= it->second;
    return false;
  }

  const std::string db(table->s->db.str, table->s->db.length);
  const std::string name(table->s->table_name.str, table->s->table_name.length);
  std::vector<int64_t> counts(1);
  if (duckdb_query_counts(thd, duckdb_foreign_key_count_query(db, name),
                          &counts))
    return true;
  *in_fk= counts[0] > 0;
  cache[key]= *in_fk;
  return false;
}

/**
  ALTER TABLE reaches create() for the shadow table of an ALGORITHM=COPY
  alter, where check_if_supported_inplace_alter() is not consulted. The server
  does not know the FOREIGN KEYs, so refuse here what they do not allow.

  @param[out] new_names  the new names of renamed columns, see
                         note_foreign_keys()
  @return true on error, the error is reported.
*/
static bool check_alter_foreign_keys(
    THD *thd, const HA_CREATE_INFO *create_info, const DatabaseTableNames &dt,
    std::map<std::string, std::string> *new_names, bool *has_keys)
{
  *has_keys= false;
  if (thd->lex->sql_command == SQLCOM_CREATE_TABLE ||
      !create_info->alter_info)
    return false;

  List_iterator<Key> it(create_info->alter_info->key_list);
  Key *key;
  while ((key= it++))
  {
    if (key->type == Key::FOREIGN_KEY && !key->old)
    {
      report_add_foreign_key_unsupported();
      return true;
    }
  }

  const TABLE_LIST *src= thd->lex->query_tables;
  if (!src || !src->table || src->table->file->ht != duckdb_hton)
    return false;
  const DatabaseTableNames source(src->table->s->normalized_path.str);
  auto &con= get_duckdb_context(thd)->get_connection();
  try
  {
    *has_keys=
        myduck::has_foreign_keys(con, source.db_name, source.table_name);
    if (!*has_keys)
      return false;
    if (create_info->alter_info->flags & ALTER_RENAME ||
        source.db_name != dt.db_name)
    {
      my_printf_error(ER_ALTER_OPERATION_NOT_SUPPORTED,
                      "DuckDB: cannot rename '%s': it takes part in a "
                      "FOREIGN KEY",
                      MYF(0), source.table_name.c_str());
      return true;
    }

    std::set<std::string> kept;
    List_iterator<Create_field> columns(create_info->alter_info->create_list);
    while (const Create_field *column= columns++)
    {
      if (!column->field)
        continue;
      const std::string old_name=
          duckdb::StringUtil::Lower(column->field->field_name.str);
      kept.insert(old_name);
      if (!system_charset_info->strnncoll(
              column->field->field_name.str, column->field->field_name.length,
              column->field_name.str, column->field_name.length))
        continue;
      (*new_names)[old_name]= column->field_name.str;
    }
    for (const bool as_child : {true, false})
      for (const auto &column : myduck::foreign_key_columns(
               con, source.db_name, source.table_name, as_child))
        if (!kept.count(duckdb::StringUtil::Lower(column)))
        {
          my_printf_error(as_child ? ER_FK_COLUMN_CANNOT_DROP
                                   : ER_FK_COLUMN_CANNOT_DROP_CHILD,
                          "Cannot drop column '%s': a FOREIGN KEY uses it",
                          MYF(0), column.c_str());
          return true;
        }
    return false;
  }
  catch (const std::exception &e)
  {
    push_duckdb_query_error(duckdb::ErrorData(e).Message());
    return true;
  }
}

/**
  Keep other sessions from writing to the tables that change with this one. A
  DuckDB transaction sees what was committed before it began, so this must come
  before the transaction that replaces the table.
*/
static bool lock_changed_tables(THD *thd, const std::string &db,
                                const std::string &table)
{
  auto con= myduck::DuckdbManager::CreateConnection();
  if (!con)
    return true;
  for (std::vector<std::string> locked;;)
  {
    const auto tables= myduck::changed_with_table(*con, db, table);
    if (tables == locked)
      return false;
    locked= tables;
    MDL_request_list locks;
    for (std::string name : tables)
    {
      std::string lock_db= db;
      if (lower_case_table_names)
      {
        name= duckdb::StringUtil::Lower(name);
        lock_db= duckdb::StringUtil::Lower(db);
      }
      MDL_request *request= new (thd->mem_root) MDL_request;
      MDL_REQUEST_INIT(request, MDL_key::TABLE, lock_db.c_str(), name.c_str(),
                       MDL_SHARED_NO_WRITE, MDL_TRANSACTION);
      locks.push_front(request);
    }
    if (!locks.is_empty() &&
        thd->mdl_context.acquire_locks(&locks,
                                       thd->variables.lock_wait_timeout))
      return true;
  }
}

/**
  Put the copy that ALTER TABLE made of a table with FOREIGN KEYs in the place
  of the table, in the open transaction.
*/
static bool replace_table(duckdb::Connection &con, const std::string &db,
                          const std::string &table, const std::string &copy)
{
  try
  {
    const std::string sequence= myduck::find_autoinc_sequence(con, db, table);
    myduck::replace_table(con, db, table, copy);
    std::string error;
    if (!sequence.empty() &&
        drop_table_sequence(con, db, table, sequence, error))
    {
      push_duckdb_query_error(error);
      return true;
    }
    return false;
  }
  catch (const std::exception &e)
  {
    push_duckdb_query_error(duckdb::ErrorData(e).Message());
    return true;
  }
}

static bool lock_parents(THD *thd, const HA_CREATE_INFO *create_info,
                         const std::string &schema_name,
                         const std::string &table_name)
{
  if (!create_info->alter_info)
    return false;
  MDL_request_list parent_locks;
  List_iterator<Key> pre(create_info->alter_info->key_list);
  Key *pk;
  while ((pk= pre++))
  {
    if (pk->type != Key::FOREIGN_KEY || pk->old)
      continue;
    auto *pfk= static_cast<Foreign_key *>(pk);
    std::string pdb= pfk->ref_db.str
                         ? std::string(pfk->ref_db.str, pfk->ref_db.length)
                         : schema_name;
    std::string ptable(pfk->ref_table.str, pfk->ref_table.length);
    /* The checks below refuse these two cases. */
    if (!same_name(pdb, schema_name) || same_name(ptable, table_name))
      continue;

    TABLE_LIST parent;
    LEX_CSTRING parent_db= {pdb.c_str(), pdb.length()};
    LEX_CSTRING parent_name= {ptable.c_str(), ptable.length()};
    parent.init_one_table(&parent_db, &parent_name, nullptr, TL_IGNORE);
    if (check_some_access(thd, COL_DML_ACLS | REFERENCES_ACL, &parent) ||
        parent.grant.want_privilege)
    {
      my_error(ER_TABLEACCESS_DENIED_ERROR, MYF(0), "REFERENCES",
               thd->security_ctx->priv_user, thd->security_ctx->host_or_ip,
               pdb.c_str(), ptable.c_str());
      return true;
    }

    /* The names are copied by the request; lower case as the server does */
    if (lower_case_table_names)
    {
      for (auto &c : pdb)
        c= my_tolower(system_charset_info, c);
      for (auto &c : ptable)
        c= my_tolower(system_charset_info, c);
    }
    MDL_request *req= new (thd->mem_root) MDL_request;
    MDL_REQUEST_INIT(req, MDL_key::TABLE, pdb.c_str(), ptable.c_str(),
                     MDL_SHARED_NO_WRITE, MDL_TRANSACTION);
    parent_locks.push_front(req);
  }
  return !parent_locks.is_empty() &&
         thd->mdl_context.acquire_locks(&parent_locks,
                                        thd->variables.lock_wait_timeout);
}

static bool lock_own_parents(THD *thd, duckdb::Connection &con,
                             const std::string &db_name,
                             const std::string &table_name,
                             enum_mdl_type type)
{
  MDL_request_list locks;
  for (std::string name : myduck::parents_of(con, db_name, table_name))
  {
    std::string db= db_name;
    if (lower_case_table_names)
    {
      name= duckdb::StringUtil::Lower(name);
      db= duckdb::StringUtil::Lower(db);
    }
    MDL_request *request= new (thd->mem_root) MDL_request;
    MDL_REQUEST_INIT(request, MDL_key::TABLE, db.c_str(), name.c_str(),
                     type, MDL_TRANSACTION);
    locks.push_front(request);
  }
  return !locks.is_empty() &&
         thd->mdl_context.acquire_locks(&locks,
                                        thd->variables.lock_wait_timeout);
}

/**
  DuckDB accepts a FOREIGN KEY only if the referenced columns of the parent
  carry a PRIMARY KEY or UNIQUE constraint, but a parent created with
  duckdb_ignore_pk=ON (or before primary key generation) has no such
  constraint in DuckDB. So, before the child is created, add a PRIMARY KEY
  on the referenced columns of every parent that has no such constraint yet.

  All foreign keys are validated before the first parent is altered, so a
  statement rejected by these checks does not leave a key behind. Pending
  batched rows are flushed first, because the catalog queries and the ALTER
  must see the parent's current data (an ADD PRIMARY KEY checks it). A failure
  reported by DuckDB itself after the first ALTER can still leave one under
  autocommit=0, where the statement is not rolled back, unless the error
  invalidates the DuckDB transaction. @c err_type then receives the type of
  that error. Messages about the added keys are returned in @c notes, to be
  pushed by the caller.

  @return true on error, the error is reported.
*/
static bool ensure_fk_parent_keys(THD *thd, const HA_CREATE_INFO *create_info,
                                  const std::string &schema_name,
                                  const std::string &table_name,
                                  std::vector<std::string> *notes,
                                  duckdb::ExceptionType *err_type)
{
  if (!create_info->alter_info)
    return false;

  struct parent_key
  {
    std::string db, table, names_plain, names_quoted;
    std::vector<std::string> sorted_names;
  };
  std::vector<parent_key> to_add;

  auto *ctx= get_duckdb_context(thd);
  bool flushed= false;

  /*
    Authorize and lock the parents before anything is looked up or changed
    in DuckDB, which knows nothing of the server's privileges and locks.

    Privilege: the server checked an unqualified parent against the current
    database (check_fk_parent_table_access()), but the key is created on the
    database of the child, as the emitted FOREIGN KEY names it. Check the
    parent that is really used, with the privileges the server accepts: any
    table level privilege on it.

    Lock: the server only built a grant check for the parent, it did not lock
    it. Take a metadata lock that excludes other DDL and writers of the
    parent, so a concurrent DROP or ALTER of it, or LOCK TABLES ... WRITE
    held by another session, is waited for, and the parent cannot change
    between the checks below and the ALTER that adds its key. All parents
    are requested together; the server sorts them, so two statements lock
    several parents in the same order. The locks last to the end of the
    transaction.
  */
  if (lock_parents(thd, create_info, schema_name, table_name))
    return true;

  List_iterator<Key> it(create_info->alter_info->key_list);
  Key *key;
  while ((key= it++))
  {
    if (key->type != Key::FOREIGN_KEY || key->old)
      continue;
    auto *fk= static_cast<Foreign_key *>(key);
    /* mysql_prepare_create_table() always fills in the referenced columns. */
    DBUG_ASSERT(fk->ref_columns.elements);

    std::string ref_db= fk->ref_db.str
                            ? std::string(fk->ref_db.str, fk->ref_db.length)
                            : schema_name;
    std::string ref_table(fk->ref_table.str, fk->ref_table.length);

    if (!same_name(ref_db, schema_name))
    {
      my_printf_error(ER_ALTER_OPERATION_NOT_SUPPORTED,
                      "DuckDB: FOREIGN KEY on '%s' references '%s.%s', which "
                      "is in another database; DuckDB does not support "
                      "foreign keys across schemas",
                      MYF(0), table_name.c_str(), ref_db.c_str(),
                      ref_table.c_str());
      return true;
    }

    if (same_name(ref_table, table_name))
    {
      my_printf_error(ER_ALTER_OPERATION_NOT_SUPPORTED,
                      "DuckDB: self-referencing FOREIGN KEY on '%s' is not "
                      "supported",
                      MYF(0), table_name.c_str());
      return true;
    }

    std::string names_lower, names_plain, names_quoted;
    std::vector<std::string> sorted_names;
    List_iterator_fast<Key_part_spec> cit(fk->ref_columns);
    while (const Key_part_spec *part= cit++)
    {
      std::string col(part->field_name.str, part->field_name.length);
      std::string lower_col= col;
      std::transform(lower_col.begin(), lower_col.end(), lower_col.begin(),
                     [](unsigned char c) { return std::tolower(c); });
      sorted_names.push_back(lower_col);
      if (!names_lower.empty())
      {
        names_lower+= ",";
        names_plain+= ",";
        names_quoted+= ",";
      }
      names_lower+= duckdb_lower_literal(col);
      names_plain+= col;
      names_quoted+= quote_duckdb_identifier(col);
    }
    std::sort(sorted_names.begin(), sorted_names.end());

    /* An earlier FK of this statement already asked for a key on the parent. */
    bool pending= false;
    for (const auto &p : to_add)
    {
      if (!same_name(p.db, ref_db) || !same_name(p.table, ref_table))
        continue;
      if (p.sorted_names != sorted_names)
      {
        my_printf_error(ER_ALTER_OPERATION_NOT_SUPPORTED,
                        "DuckDB: FOREIGN KEY on '%s' references (%s) of "
                        "'%s.%s', but another FOREIGN KEY of this statement "
                        "needs a different PRIMARY KEY there",
                        MYF(0), table_name.c_str(), names_plain.c_str(),
                        ref_db.c_str(), ref_table.c_str());
        return true;
      }
      pending= true;
    }
    if (pending)
      continue;

    if (!flushed)
    {
      std::string flush_error;
      if (ctx->flush_appenders(flush_error))
      {
        push_duckdb_query_error(flush_error);
        return true;
      }
      flushed= true;
    }

    const std::string where=
        " WHERE schema_name=" + duckdb_name_literal(ref_db) +
        " AND table_name=" + duckdb_name_literal(ref_table);
    const std::string constraints= "FROM duckdb_constraints()" + where;
    std::vector<int64_t> counts(3);
    std::string parent_index;
    if (duckdb_query_counts(
            thd,
            "SELECT (SELECT count(*) FROM duckdb_tables()" + where +
                "), (SELECT count(*) " + constraints +
                " AND constraint_type IN ('PRIMARY KEY','UNIQUE')"
                " AND list_sort(list_transform(constraint_column_names,"
                " lambda x: lower(x))) = list_sort([" + names_lower + "])),"
                " (SELECT count(*) " + constraints +
                " AND constraint_type='PRIMARY KEY')",
            &counts))
      return true;

    if (counts[0] == 0)
    {
      my_printf_error(ER_ALTER_OPERATION_NOT_SUPPORTED,
                      "DuckDB: FOREIGN KEY on '%s' references '%s.%s', which "
                      "does not exist or is not a DuckDB table",
                      MYF(0), table_name.c_str(), ref_db.c_str(),
                      ref_table.c_str());
      return true;
    }
    if (counts[1] > 0)
      continue; /* the referenced columns already form a key */
    if (counts[2] > 0)
    {
      my_printf_error(ER_ALTER_OPERATION_NOT_SUPPORTED,
                      "DuckDB: FOREIGN KEY on '%s' references (%s) of '%s.%s', "
                      "which are not its PRIMARY KEY columns",
                      MYF(0), table_name.c_str(), names_plain.c_str(),
                      ref_db.c_str(), ref_table.c_str());
      return true;
    }
    if (get_pk_index_exprs(ctx->get_connection(), ref_db, ref_table,
                           parent_index))
      return true;
    if (!parent_index.empty())
    {
      my_printf_error(ER_ALTER_OPERATION_NOT_SUPPORTED,
                      "DuckDB: FOREIGN KEY on '%s' references '%s.%s', whose "
                      "PRIMARY KEY has text of a collation other than _bin",
                      MYF(0), table_name.c_str(), ref_db.c_str(),
                      ref_table.c_str());
      return true;
    }
    to_add.push_back(
        {ref_db, ref_table, names_plain, names_quoted, sorted_names});
  }

  /*
    The server authorizes the CREATE-time reference to a parent with a table
    level privilege such as SELECT (check_fk_parent_table_access()), which
    does not allow changing the parent. Adding a PRIMARY KEY does change it:
    it makes the parent refuse duplicates it accepted before. So the user
    must be able to ALTER the parent; check all of them before the first
    ALTER, so a refusal leaves the parents unchanged.
  */
  for (const auto &p : to_add)
  {
    TABLE_LIST parent;
    LEX_CSTRING parent_db= {p.db.c_str(), p.db.length()};
    LEX_CSTRING parent_table= {p.table.c_str(), p.table.length()};
    parent.init_one_table(&parent_db, &parent_table, nullptr, TL_READ);
    if (check_table_access(thd, ALTER_ACL, &parent, false, 1, false))
      return true;
  }

  for (const auto &p : to_add)
  {
    auto res= myduck::duckdb_query(
        ctx->get_connection(),
        "ALTER TABLE " + quote_duckdb_identifier(p.db) + "." +
            quote_duckdb_identifier(p.table) + " ADD PRIMARY KEY (" +
            p.names_quoted + ")");
    if (res->HasError())
    {
      *err_type= res->GetErrorType();
      push_duckdb_query_error("adding PRIMARY KEY (" + p.names_plain +
                              ") to '" + p.db + "." + p.table +
                              "' for the FOREIGN KEY on '" + table_name +
                              "': " + res->GetError());
      return true;
    }
    notes->push_back("DuckDB: added PRIMARY KEY (" + p.names_plain + ") to '" +
                     p.db + "." + p.table + "' in DuckDB, as required by the "
                     "FOREIGN KEY on '" + table_name + "'");
  }
  return false;
}

static void report_name_taken(const std::string &db, const std::string &table,
                              const myduck::CatalogName &found)
{
  if (!found.exact)
    my_printf_error(ER_TABLE_EXISTS_ERROR,
                    "DuckDB does not tell '%s.%s' from its table '%s.%s': it "
                    "compares names without case",
                    MYF(0), db.c_str(), table.c_str(), found.db.c_str(),
                    found.table.c_str());
  else
    my_printf_error(ER_TABLE_EXISTS_ERROR,
                    "DuckDB still has a table '%s.%s' that MariaDB does not "
                    "know. DROP TABLE removes it; if MariaDB has another table "
                    "of this name, rename that one first",
                    MYF(0), db.c_str(), table.c_str());
}

/** The name that a table being created has after the statement */
static std::string lasting_name(THD *thd, const DatabaseTableNames &dt)
{
  if (!duckdb::StringUtil::StartsWith(dt.table_name, "#sql-alter"))
    return dt.table_name;
  if (thd->lex->alter_info.flags & ALTER_RENAME)
  {
    const std::string name(thd->lex->name.str, thd->lex->name.length);
    return lower_case_table_names ? duckdb::StringUtil::Lower(name) : name;
  }
  const TABLE_LIST *source= thd->lex->first_select_lex()->table_list.first;
  return source && source->table
             ? DatabaseTableNames(source->table->s->normalized_path.str)
                   .table_name
             : dt.table_name;
}

static bool refuse_taken_name(THD *thd, const DatabaseTableNames &dt)
{
  const std::string name= lasting_name(thd, dt);
  if (duckdb::StringUtil::StartsWith(dt.table_name, "#sql-alter"))
  {
    const TABLE_LIST *source= thd->lex->first_select_lex()->table_list.first;
    if (!source || !source->table)
      return false;
    const DatabaseTableNames old_t(source->table->s->normalized_path.str);
    if (source->table->file->ht == duckdb_hton && dt.db_name == old_t.db_name &&
        name == old_t.table_name)
      return false;
  }
  try
  {
    const auto found= myduck::find_in_catalog(
        get_duckdb_context(thd)->get_connection(), dt.db_name, name);
    if (found.taken)
      report_name_taken(dt.db_name, name, found);
    return found.taken;
  }
  catch (const std::exception &e)
  {
    push_duckdb_query_error(duckdb::ErrorData(e).Message());
    return true;
  }
}

int ha_duckdb::create_in_duckdb(const char *name, TABLE *form,
                                HA_CREATE_INFO *create_info,
                                bool own_transaction)
{
  DBUG_ENTER("ha_duckdb::create_in_duckdb");
  THD *thd= ha_thd();

  int ret= duckdb_register_trx(thd);
  if (ret)
    DBUG_RETURN(ret);

  DatabaseTableNames dt(name);
  myduck::CdcStage::RetainBreak(dt.db_name, dt.table_name);
  CreateTableConvertor convertor(thd, form, create_info, dt.db_name,
                                 dt.table_name);

  /* Before convertor.check(): an ADD FOREIGN KEY by ALTER is reported as
     such, not through the CREATE-time checks of the shadow table. */
  std::vector<std::string> fk_notes;
  std::map<std::string, std::string> new_names;
  bool has_foreign_keys= false;
  if (check_alter_foreign_keys(thd, create_info, dt, &new_names,
                               &has_foreign_keys) ||
      convertor.check())
    DBUG_RETURN(HA_DUCKDB_CREATE_ERROR);

  /*
    Under autocommit=0 the statement is not rolled back in DuckDB (see
    duckdb_rollback()), so a key added to a parent stays even when this
    statement fails, unless DuckDB's error invalidated the transaction.
    Tell the user, as the success path does.
  */
  auto report_leftover_keys= [&](duckdb::ExceptionType type)
  {
    /* After an error that invalidates the transaction the DuckDB transaction
       is rolled back, so the key is gone. */
    if (own_transaction ||
        !(thd->variables.option_bits & OPTION_NOT_AUTOCOMMIT) ||
        duckdb::Exception::InvalidatesTransaction(type))
      return;
    for (const auto &note : fk_notes)
      push_warning_printf(thd, Sql_condition::WARN_LEVEL_WARN,
                          ER_UNKNOWN_ERROR,
                          "%s; the statement failed, but the key stays "
                          "because autocommit=0",
                          note.c_str());
  };

  if (refuse_taken_name(thd, dt))
    DBUG_RETURN(HA_DUCKDB_CREATE_ERROR);

  duckdb::ExceptionType err_type= duckdb::ExceptionType::INVALID;
  if (ensure_fk_parent_keys(thd, create_info, dt.db_name, dt.table_name,
                            &fk_notes, &err_type))
  {
    report_leftover_keys(err_type);
    DBUG_RETURN(HA_DUCKDB_CREATE_ERROR);
  }

  /* The FK lookups of the transaction, see table_in_foreign_key() */
  get_duckdb_context(thd)->fk_tables().clear();

  auto *ctx= get_duckdb_context(thd);
  if (find_autoinc_field(form))
  {
    std::string error;
    try
    {
      bool replace= false;
      const std::string sequence= myduck::choose_autoinc_sequence(
          ctx->get_connection(), dt.db_name, dt.table_name,
          lasting_name(thd, dt), &replace);
      convertor.set_autoinc_sequence(sequence, replace);
    }
    catch (const std::exception &e)
    {
      error= duckdb::ErrorData(e).Message();
    }
    catch (...)
    {
      error= "unknown exception";
    }
    if (!error.empty())
    {
      push_duckdb_query_error(error);
      report_leftover_keys(duckdb::ExceptionType::INVALID);
      DBUG_RETURN(HA_DUCKDB_CREATE_ERROR);
    }
  }

  std::string query= convertor.translate();

  auto query_result= myduck::duckdb_query(ctx->get_connection(), query);

  if (query_result->HasError())
  {
    push_duckdb_query_error(query_result->GetError());
    report_leftover_keys(query_result->GetErrorType());
    DBUG_RETURN(HA_DUCKDB_CREATE_ERROR);
  }

  if (has_foreign_keys)
  {
    try
    {
      myduck::note_foreign_keys(ctx->get_connection(), dt.db_name,
                                lasting_name(thd, dt), dt.table_name,
                                new_names);
    }
    catch (const std::exception &e)
    {
      push_duckdb_query_error(duckdb::ErrorData(e).Message());
      DBUG_RETURN(HA_DUCKDB_CREATE_ERROR);
    }
  }

  /*
    A lasting change to a table that the statement does not name, hence a
    Warning: a Note would be hidden by sql_notes=0.
  */
  for (const auto &note : fk_notes)
    push_warning_printf(thd, Sql_condition::WARN_LEVEL_WARN, ER_UNKNOWN_ERROR,
                        "%s", note.c_str());

  /* The server does not know the constraint. SHOW CREATE TABLE and mysqldump
     need get_foreign_key_create_info(), information_schema and DROP FOREIGN
     KEY need get_foreign_key_list(); ha_duckdb has neither. */
  if (create_info->alter_info)
  {
    List_iterator<Key> it(create_info->alter_info->key_list);
    Key *key;
    while ((key= it++))
    {
      if (key->type == Key::FOREIGN_KEY && !key->old)
      {
        push_warning_printf(
            thd, Sql_condition::WARN_LEVEL_NOTE, ER_UNKNOWN_ERROR,
            "DuckDB: the FOREIGN KEYs of '%s' are enforced by DuckDB, but "
            "SHOW CREATE TABLE, information_schema and mysqldump do not "
            "show them",
            dt.table_name.c_str());
        break;
      }
    }
  }

  DBUG_RETURN(0);
}

/**
  An applier has to run an ALTER with LOCK=NONE that the source could run. The
  server refuses it for a copy in DuckDB, so ask for a shared lock.
*/
static void replace_lock_none(THD *thd, HA_CREATE_INFO *create_info)
{
  if (myduck::thd_is_replication_applier(thd) &&
      thd_sql_command(thd) == SQLCOM_ALTER_TABLE && create_info->alter_info &&
      create_info->alter_info->requested_lock ==
          Alter_info::ALTER_TABLE_LOCK_NONE)
    create_info->alter_info->requested_lock= Alter_info::ALTER_TABLE_LOCK_SHARED;
}

int ha_duckdb::create(const char *name, TABLE *form,
                      HA_CREATE_INFO *create_info)
{
  DBUG_ENTER("ha_duckdb::create");
  THD *thd= ha_thd();
  replace_lock_none(thd, create_info);
  DatabaseTableNames dt(name);
  auto *ctx= get_duckdb_context(thd);
  auto &stmt= begin_ddl_statement(thd);
  if (thd->lex->sql_command == SQLCOM_CREATE_TABLE &&
      stmt.replaces(dt.db_name, dt.table_name))
  {
    std::string error_msg;
    int error= create_in_duckdb(name, form, create_info, true);
    if (!error)
    {
      stmt.uncommitted.push_back({dt.db_name, "", dt.table_name});
      if (creates_with_rows(thd) || !commit_ddl(thd, error_msg))
        DBUG_RETURN(0);
      push_duckdb_query_error(error_msg);
      error= HA_DUCKDB_CREATE_ERROR;
    }
    if (ctx->duckdb_trans_rollback(error_msg))
      sql_print_warning("DuckDB: rollback of a failed statement failed: %s",
                        error_msg.c_str());
    stmt.uncommitted.clear();
    if (stmt.state == myduck::DdlStatement::OPEN)
      stmt.state= myduck::DdlStatement::FAILED;
    DBUG_RETURN(error);
  }

  if (thd->lex->sql_command == SQLCOM_CREATE_TABLE && !ctx->has_transaction() &&
      lock_parents(thd, create_info, dt.db_name, dt.table_name))
    DBUG_RETURN(HA_DUCKDB_CREATE_ERROR);

  const bool own_transaction= thd->lex->sql_command == SQLCOM_CREATE_TABLE &&
                              !creates_with_rows(thd);
  int error= create_in_duckdb(name, form, create_info, own_transaction);
  if (own_transaction)
    error= finish_own_transaction(thd, error);
  if (!error && own_transaction && dt.table_name[0] != '#')
    myduck::note_replaced_table(dt.db_name, dt.table_name);
  DBUG_RETURN(error);
}

/*
  Whether DuckDB has any FOREIGN KEY at all: without one the check of a
  multi-table DROP TABLE below has nothing to find. Looked up once per
  statement (query_id), not once per listed table. A failed lookup counts as
  "yes", so that the check runs and reports it.
*/
static bool any_foreign_key(THD *thd)
{
  static thread_local struct
  {
    THD *thd= nullptr;
    query_id_t query_id= 0;
    bool any= true;
  } cached;

  if (cached.thd == thd && cached.query_id == thd->query_id)
    return cached.any;

  bool any= true;
  auto *ctx= get_duckdb_context(thd);
  if (ctx && ctx->has_connection())
  {
    auto res= myduck::duckdb_query(
        ctx->get_connection(),
        "SELECT count(*) FROM duckdb_constraints() WHERE "
        "constraint_type='FOREIGN KEY'");
    if (!res->HasError())
    {
      try
      {
        auto chunk= res->Fetch();
        if (chunk && chunk->size())
        {
          auto val= chunk->GetValue(0, 0);
          if (!val.IsNull())
            any= val.GetValue<int64_t>() > 0;
        }
      }
      catch (...)
      {
      }
    }
  }
  cached= {thd, thd->query_id, any};
  return any;
}

/*
  The server deletes the .frm of each table whose drop succeeded, and a
  multi-table DROP TABLE that fails halfway keeps the drops before it. So the
  whole list is checked before the first DuckDB table is dropped, and every
  DuckDB table of such a statement is refused alike. The verdict is the same on
  every call of the statement, so it is computed once (per query_id) and
  reported on each call.

  @return true if the statement is refused, the error is reported.
*/
static bool check_multi_drop(THD *thd)
{
  static thread_local struct
  {
    THD *thd= nullptr;
    query_id_t query_id= 0;
    int verdict= 0; /* 0 fine, 1 refused, 2 lookup failed (reported once) */
    std::string refused;
  } cached;

  if (cached.thd != thd || cached.query_id != thd->query_id)
  {
    cached= {thd, thd->query_id, 0, ""};
    if (any_foreign_key(thd))
    {
      std::vector<std::pair<std::string, std::string>> before;
      for (TABLE_LIST *t= thd->lex->query_tables; t && !cached.verdict;
           t= t->next_global)
      {
        if (!t->db.str || !t->table_name.str)
          continue;
        /*
          A TEMPORARY table of that name is dropped instead of the real one.
          The server drops it as soon as it reaches it, so it cannot be found
          by name any more at a later call. Only a real table has a metadata
          lock ticket in the list, taken before the first drop (sql_table.cc,
          mysql_rm_table_no_locks()). Under LOCK TABLES it is the ticket of
          the table lock, which is upgraded to exclusive only when the table
          is reached, so the lock type is not tested.
        */
        if (!t->mdl_request.ticket)
          continue;
        std::string tdb(t->db.str, t->db.length);
        std::string tn(t->table_name.str, t->table_name.length);
        int64_t fk_count= 0;
        /* Children of this table that are not dropped before it. */
        if (duckdb_fk_count(thd, tdb, tn, false, before, &fk_count))
          cached.verdict= 2;
        else if (fk_count > 0)
        {
          cached.verdict= 1;
          cached.refused= tn;
        }
        else
          before.emplace_back(tdb, tn);
      }
    }
    if (cached.verdict == 2)
      return true;
  }

  if (cached.verdict == 1)
    my_printf_error(ER_ALTER_OPERATION_NOT_SUPPORTED,
                    "DuckDB: cannot drop '%s': it is referenced by a "
                    "FOREIGN KEY of a table not dropped before it",
                    MYF(0), cached.refused.c_str());
  return cached.verdict != 0;
}

static bool defer_drop(THD *thd, const DatabaseTableNames &dt)
{
  if (deferred_drops.thd != thd || deferred_drops.query_id != thd->query_id)
    deferred_drops= {thd, thd->query_id, {}};
  deferred_drops.tables.emplace_back(dt.db_name, dt.table_name);

  auto &stmt= begin_ddl_statement(thd);
  stmt.postpones_drops= true;
  auto result= myduck::duckdb_query(
      get_duckdb_context(thd)->get_connection(),
      myduck::change_log_write_query(stmt.log_id,
                                     {{dt.db_name, dt.table_name, ""}},
                                     false));
  if (result->HasError())
  {
    push_duckdb_query_error(result->GetError());
    return true;
  }
  stmt.keep_log();
  return false;
}

int ha_duckdb::drop_in_duckdb(const char *name)
{
  DBUG_ENTER("ha_duckdb::drop_in_duckdb");
  THD *thd= ha_thd();

  int ret= duckdb_register_trx(thd);
  if (ret)
    DBUG_RETURN(ret);

  DatabaseTableNames dt(name);
  myduck::CdcStage::RetainBreak(dt.db_name, dt.table_name);
  /* The FK lookups of the transaction, see table_in_foreign_key() */
  get_duckdb_context(thd)->fk_tables().clear();

  if (thd->lex->sql_command == SQLCOM_DROP_TABLE &&
      !thd->lex->tmp_table() && thd->lex->query_tables &&
      thd->lex->query_tables->next_global && check_multi_drop(thd))
    DBUG_RETURN(HA_DUCKDB_DROP_TABLE_ERROR);

  /*
    DROP DATABASE visits the tables in an order of its own. A parent that a
    child still references cannot be dropped, and DuckDB may invalidate the
    transaction when it refuses: every later statement then fails. Do not
    send such a DROP, leave the table to duckdb_drop_database(), which runs
    after the children are gone. A failed count is not fatal: the DROP below
    then reports what it finds.
  */
  if (thd->lex->sql_command == SQLCOM_DROP_DB)
  {
    int64_t referenced= 0;
    if (!duckdb_fk_count(thd, dt.db_name, dt.table_name, false, {},
                         &referenced) &&
        referenced > 0)
    {
      DBUG_RETURN(defer_drop(thd, dt) ? HA_DUCKDB_DROP_TABLE_ERROR : 0);
    }
  }

  std::string query= "DROP TABLE IF EXISTS " +
                     quote_duckdb_identifier(dt.db_name) + "." +
                     quote_duckdb_identifier(dt.table_name);

  auto *ctx= get_duckdb_context(thd);
  std::string sequence, seq_error;
  if (find_table_sequence(ctx->get_connection(), dt.db_name, dt.table_name,
                          sequence, seq_error))
  {
    push_duckdb_query_error(seq_error);
    DBUG_RETURN(HA_DUCKDB_DROP_TABLE_ERROR);
  }
  auto query_result= myduck::duckdb_query(ctx->get_connection(), query);

  if (query_result == nullptr)
    DBUG_RETURN(HA_DUCKDB_DROP_TABLE_ERROR);
  if (query_result->HasError())
  {
    /*
      DROP DATABASE drops the tables in the order the server visits them, and
      DuckDB refuses to drop a parent before its child. Leave such a table to
      the drop of duckdb_drop_database(), which runs after the children are
      gone and reports a failure to the client. Any other error is a real one.
      Every CatalogException is deferred, not only the parent-before-child
      one: the later drop reports what still fails. The AUTO_INCREMENT
      sequence of such a table goes with it there.

      DuckDB raises that refusal as a CatalogException. Under its default
      transaction invalidation policy a CATALOG error leaves the transaction
      usable, so the later drops can still run in it. Most other error
      classes invalidate it, so they are reported, not deferred.
    */
    if (thd->lex->sql_command == SQLCOM_DROP_DB &&
        query_result->GetErrorType() == duckdb::ExceptionType::CATALOG)
    {
      DBUG_PRINT("info", ("deferring DROP TABLE of %s.%s to DROP DATABASE: %s",
                          dt.db_name.c_str(), dt.table_name.c_str(),
                          query_result->GetError().c_str()));
      DBUG_RETURN(defer_drop(thd, dt) ? HA_DUCKDB_DROP_TABLE_ERROR : 0);
    }
    push_duckdb_query_error(query_result->GetError());
    DBUG_RETURN(HA_DUCKDB_DROP_TABLE_ERROR);
  }

  /* The AUTO_INCREMENT sequence goes after the table, see the helper. */
  if (drop_table_sequence(ctx->get_connection(), dt.db_name, dt.table_name,
                          sequence, seq_error))
  {
    push_duckdb_query_error(seq_error);
    DBUG_RETURN(HA_DUCKDB_DROP_TABLE_ERROR);
  }

  DBUG_RETURN(0);
}

static int drop_at_once(duckdb::Connection &con, const std::string &db,
                        const std::string &table,
                        const std::string &log_change)
{
  std::string sequence, error;
  auto run= [&](const std::string &query) {
    auto result= myduck::duckdb_query(con, query);
    if (result->HasError())
      error= result->GetError();
    return result->HasError();
  };
  if (!myduck::find_in_catalog(con, db, table).exact)
    return HA_ERR_NO_SUCH_TABLE;
  if (run("BEGIN") || find_table_sequence(con, db, table, sequence, error) ||
      run("DROP TABLE " + quote_duckdb_identifier(db) + "." +
          quote_duckdb_identifier(table)) ||
      drop_table_sequence(con, db, table, sequence, error) ||
      (!log_change.empty() && run(log_change)) || run("COMMIT"))
  {
    if (con.HasActiveTransaction())
      myduck::duckdb_query(con, "ROLLBACK");
    push_duckdb_query_error(error);
    return HA_DUCKDB_DROP_TABLE_ERROR;
  }
  return 0;
}

static std::string forget_created_query(const std::string &log_table,
                                        const std::string &seq)
{
  return "UPDATE " + log_table + " SET done = false WHERE seq = " + seq;
}

static int recover_drop(const DatabaseTableNames &dt)
{
  auto con= myduck::DuckdbManager::CreateConnection();
  if (!con)
    return HA_DUCKDB_DROP_TABLE_ERROR;
  try
  {
    const myduck::TableRename created{dt.db_name, "", dt.table_name};
    std::string seq;
    for (const auto &log_table : myduck::change_log_tables(*con))
    {
      if (myduck::change_log_find(*con, log_table, created, true, &seq))
        return drop_at_once(*con, dt.db_name, dt.table_name,
                               forget_created_query(log_table, seq));
      if (myduck::change_log_find(*con, log_table, created, false, &seq))
        return HA_ERR_NO_SUCH_TABLE;
    }
    return drop_at_once(*con, dt.db_name, dt.table_name, "");
  }
  catch (const std::exception &e)
  {
    push_duckdb_query_error(duckdb::ErrorData(e).Message());
    return HA_DUCKDB_DROP_TABLE_ERROR;
  }
}

static int drop_replacement(THD *thd, myduck::DdlStatement &stmt,
                            const DatabaseTableNames &dt)
{
  auto *ctx= get_duckdb_context(thd);
  std::string error, seq;
  if (ctx->has_transaction() && ctx->duckdb_trans_rollback(error))
  {
    push_duckdb_query_error(error);
    return HA_DUCKDB_DROP_TABLE_ERROR;
  }
  stmt.uncommitted.clear();
  if (stmt.state == myduck::DdlStatement::OPEN)
    stmt.state= myduck::DdlStatement::FAILED;
  if (stmt.state == myduck::DdlStatement::FAILED)
    return 0;
  try
  {
    const std::string log_table= myduck::change_log_table(stmt.log_id);
    if (!myduck::change_log_find(ctx->get_connection(), log_table,
                                 {dt.db_name, "", dt.table_name}, true, &seq))
      return 0;
    return drop_at_once(ctx->get_connection(), dt.db_name, dt.table_name,
                           forget_created_query(log_table, seq));
  }
  catch (const std::exception &e)
  {
    push_duckdb_query_error(duckdb::ErrorData(e).Message());
    return HA_DUCKDB_DROP_TABLE_ERROR;
  }
}

static bool server_has_files(const DatabaseTableNames &dt)
{
  char path[FN_REFLEN + 1];
  build_table_filename(path, sizeof(path) - 1, dt.db_name.c_str(),
                       dt.table_name.c_str(), reg_ext, 0);
  return !access(path, F_OK);
}

int ha_duckdb::delete_table(const char *name)
{
  DBUG_ENTER("ha_duckdb::delete_table");
  THD *thd= ha_thd();
  DatabaseTableNames dt(name);
  if (!ddl_recovery_done)
    DBUG_RETURN(recover_drop(dt));

  auto &stmt= begin_ddl_statement(thd);
  if (thd->lex->sql_command == SQLCOM_CREATE_TABLE &&
      stmt.replaces(dt.db_name, dt.table_name))
  {
    register_with_server(thd);
    DBUG_RETURN(drop_replacement(thd, stmt, dt));
  }
  std::string error_msg;
  if (stmt.state == myduck::DdlStatement::OPEN && commit_ddl(thd, error_msg))
  {
    push_duckdb_query_error(error_msg);
    DBUG_RETURN(HA_DUCKDB_DROP_TABLE_ERROR);
  }

  auto *ctx= get_duckdb_context(thd);
  try
  {
    const auto found= myduck::find_in_catalog(ctx->get_connection(),
                                              dt.db_name, dt.table_name);
    const bool temporary=
        duckdb::StringUtil::StartsWith(dt.table_name, "#sql");
    if (found.taken
            ? !found.exact || (!temporary && !server_has_files(dt) &&
                               myduck::has_twin_database(dt.db_name))
            : !temporary)
      DBUG_RETURN(HA_ERR_NO_SUCH_TABLE);
    if (!ctx->has_transaction() && lock_own_parents(thd, ctx->get_connection(), dt.db_name,
                         dt.table_name, MDL_SHARED_NO_WRITE))
      DBUG_RETURN(HA_DUCKDB_DROP_TABLE_ERROR);
  }
  catch (const std::exception &e)
  {
    push_duckdb_query_error(duckdb::ErrorData(e).Message());
    DBUG_RETURN(HA_DUCKDB_DROP_TABLE_ERROR);
  }

  stmt.finished= duckdb::StringUtil::StartsWith(dt.table_name, "#sql-create");
  if (stmt.finished && ctx->duckdb_trans_begin(error_msg))
  {
    push_duckdb_query_error(error_msg);
    DBUG_RETURN(HA_DUCKDB_DROP_TABLE_ERROR);
  }

  const bool own_transaction=
      stmt.finished || thd->lex->sql_command == SQLCOM_CREATE_TABLE ||
      !ctx->has_transaction();
  int error= drop_in_duckdb(name);
  if (own_transaction)
    error= finish_own_transaction(thd, error);
  DBUG_RETURN(error);
}

/*
  The last rename that failed in rename_table(), per thread. It is valid for
  the statement that made it only: the pair is matched on query_id, so a
  stale entry (ALTER ... RENAME TO has no undo) never skips a later rename.
*/
static thread_local struct RefusedRename
{
  THD *thd= nullptr;
  query_id_t query_id= 0;
  std::string from, to;
} refused_rename;

static bool rename_in_duckdb(THD *thd, myduck::DdlStatement &stmt,
                             const DatabaseTableNames &old_t,
                             const DatabaseTableNames &new_t, bool renamed_again)
{
  auto convertor= std::make_unique<RenameTableConvertor>(
      old_t.db_name, old_t.table_name, new_t.db_name, new_t.table_name);

  if (convertor->check())
    return true;

  /*
    DuckDB renames an FK child without complaint, but its parent keeps a
    constraint that names the old child, and every later DML on the parent
    fails. A referenced parent it refuses itself, but with an error that
    aborts its transaction and hides the refusal behind the undo's error.
    Refuse both before calling DuckDB.
  */
  {
    int64_t as_child= 0, as_parent= 0;
    if (duckdb_fk_count(thd, old_t.db_name, old_t.table_name, true, {},
                        &as_child) ||
        duckdb_fk_count(thd, old_t.db_name, old_t.table_name, false, {},
                        &as_parent))
      return true;
    if (as_child > 0 || as_parent > 0)
    {
      my_printf_error(ER_ALTER_OPERATION_NOT_SUPPORTED,
                      "DuckDB: cannot rename '%s': it %s a FOREIGN KEY",
                      MYF(0), old_t.table_name.c_str(),
                      as_child > 0 ? "is the child of" : "is referenced by");
      return true;
    }
  }

  std::string query= convertor->translate();

  auto *ctx= get_duckdb_context(thd);
  std::string error_msg;
  if (ctx->flush_appenders(error_msg))
  {
    push_duckdb_query_error(error_msg);
    return true;
  }

  std::string pk_exprs;
  auto &missing= stmt.missing_key_indexes;
  const auto left_out= missing.find({old_t.db_name, old_t.table_name});
  if (left_out != missing.end())
  {
    pk_exprs= left_out->second;
    missing.erase(left_out);
  }
  else
  {
    if (get_pk_index_exprs(ctx->get_connection(), old_t.db_name,
                           old_t.table_name, pk_exprs))
      return true;
    if (!pk_exprs.empty())
      query= pk_index_drop_stmt(old_t.db_name, old_t.table_name) + query;
  }
  if (!pk_exprs.empty())
  {
    if (renamed_again)
      missing[{new_t.db_name, new_t.table_name}]= pk_exprs;
    else
      query+= pk_index_create_stmt(new_t.db_name, new_t.table_name, pk_exprs);
  }

  auto query_result= myduck::duckdb_query(ctx->get_connection(), query);

  if (query_result->HasError())
  {
    push_duckdb_query_error(query_result->GetError());
    return true;
  }

  return false;
}

static bool duckdb_run(duckdb::Connection &con, const std::string &query)
{
  auto result= myduck::duckdb_query(con, query);
  if (!result->HasError())
    return false;
  push_duckdb_query_error(result->GetError());
  return true;
}

static bool replay_rename(duckdb::Connection &con,
                          const myduck::TableRename &rename,
                          const std::string &log_change)
{
  RenameTableConvertor convertor(rename.db, rename.from, rename.db, rename.to);
  std::string query= convertor.translate(), pk_exprs;
  if (duckdb_run(con, "BEGIN"))
    return true;
  bool error= get_pk_index_exprs(con, rename.db, rename.from, pk_exprs);
  if (!error)
  {
    if (!pk_exprs.empty())
      query= pk_index_drop_stmt(rename.db, rename.from) + query +
             pk_index_create_stmt(rename.db, rename.to, pk_exprs);
    error= duckdb_run(con, query + log_change) || duckdb_run(con, "COMMIT");
  }
  if (error && con.HasActiveTransaction())
    myduck::duckdb_query(con, "ROLLBACK");
  return error;
}

static int undo_logged_rename(duckdb::Connection &con,
                              const std::vector<std::string> &log_tables,
                              const myduck::TableRename &call, bool recovery)
{
  try
  {
    std::string seq;
    for (const auto &log_table : log_tables)
    {
      if (myduck::change_log_find(con, log_table, {call.db, call.to, call.from},
                                  true, &seq))
        return replay_rename(con, call,
                             "DELETE FROM " + log_table + " WHERE seq = " + seq)
                   ? HA_DUCKDB_RENAME_ERROR
                   : 0;
      if (!recovery)
        continue;
      if (myduck::change_log_find(con, log_table, call, true, &seq))
        return 0;
      if (myduck::change_log_find(con, log_table, call, false, &seq))
        return replay_rename(con, call,
                             "UPDATE " + log_table +
                                 " SET done = true WHERE seq = " + seq)
                   ? HA_DUCKDB_RENAME_ERROR
                   : 0;
    }
  }
  catch (const std::exception &e)
  {
    push_duckdb_query_error(duckdb::ErrorData(e).Message());
    return HA_DUCKDB_RENAME_ERROR;
  }
  my_error(ER_NO_SUCH_TABLE_IN_ENGINE, MYF(0), call.db.c_str(),
           call.from.c_str());
  return HA_ERR_NO_SUCH_TABLE;
}

static int recover_rename(const myduck::TableRename &call)
{
  auto con= myduck::DuckdbManager::CreateConnection();
  if (!con)
    return HA_DUCKDB_RENAME_ERROR;
  std::vector<std::string> log_tables;
  try
  {
    log_tables= myduck::change_log_tables(*con);
    if (duckdb::StringUtil::StartsWith(call.from, "#sql-alter") &&
        myduck::find_in_catalog(*con, call.db, call.from).exact)
    {
      const auto target= myduck::find_in_catalog(*con, call.db, call.to);
      if (target.taken && !target.exact)
      {
        report_name_taken(call.db, call.to, target);
        return HA_DUCKDB_RENAME_ERROR;
      }
      if (myduck::has_noted_foreign_keys(*con, call.db, call.from))
      {
        if (duckdb_run(*con, "BEGIN"))
          return HA_DUCKDB_RENAME_ERROR;
        if (!replace_table(*con, call.db, call.to, call.from) &&
            !duckdb_run(*con, "COMMIT"))
          return 0;
        if (con->HasActiveTransaction())
          myduck::duckdb_query(*con, "ROLLBACK");
        return HA_DUCKDB_RENAME_ERROR;
      }
      const int error= drop_at_once(*con, call.db, call.to, "");
      if (error && error != HA_ERR_NO_SUCH_TABLE)
        return error;
      return replay_rename(*con, call, "") ? HA_DUCKDB_RENAME_ERROR : 0;
    }
  }
  catch (const std::exception &e)
  {
    push_duckdb_query_error(duckdb::ErrorData(e).Message());
    return HA_DUCKDB_RENAME_ERROR;
  }
  return undo_logged_rename(*con, log_tables, call, true);
}

static bool same_table(const TABLE_LIST *table, const std::string &db,
                       const std::string &name)
{
  return duckdb::StringUtil::CIEquals(
             std::string(table->db.str, table->db.length), db) &&
         (duckdb::StringUtil::CIEquals(
              std::string(table->table_name.str, table->table_name.length),
              name) ||
          duckdb::StringUtil::CIEquals(
              std::string(table->alias.str, table->alias.length), name));
}

static bool next_rename_pair(THD *thd, myduck::DdlStatement &stmt,
                             const myduck::TableRename &call)
{
  if (thd->lex->sql_command != SQLCOM_RENAME_TABLE)
    return stmt.calls.empty();
  uint pair= 0;
  for (TABLE_LIST *from= thd->lex->first_select_lex()->table_list.first;
       from && from->next_local; from= from->next_local->next_local, pair++)
    if (pair >= stmt.next_pair && same_table(from, call.db, call.from) &&
        same_table(from->next_local, call.db, call.to))
    {
      stmt.next_pair= pair + 1;
      return true;
    }
  return false;
}

static bool table_in_duckdb(THD *thd, const TABLE_LIST *table)
{
  handlerton *hton= nullptr;
  return myduck::ha_table_exists_compat(&ha_table_exists, thd, &table->db,
                                        &table->table_name, &hton) &&
         hton == duckdb_hton;
}

static bool renamed_again(THD *thd, const myduck::DdlStatement &stmt,
                          const std::string &db, const std::string &table)
{
  if (thd->lex->sql_command != SQLCOM_RENAME_TABLE)
    return false;
  uint pair= 0;
  for (TABLE_LIST *from= thd->lex->first_select_lex()->table_list.first;
       from && from->next_local; from= from->next_local->next_local, pair++)
    if (pair >= stmt.next_pair &&
        !(from->table && from->table->s->tmp_table != NO_TMP_TABLE) &&
        same_table(from, db, table))
      return true;
  return false;
}

static bool more_renames(THD *thd, const myduck::DdlStatement &stmt,
                         const myduck::TableRename &call)
{
  if (thd->lex->sql_command != SQLCOM_RENAME_TABLE)
    return false;
  std::vector<TABLE_LIST *> sources;
  uint pair= 0;
  for (TABLE_LIST *from= thd->lex->first_select_lex()->table_list.first;
       from && from->next_local; from= from->next_local->next_local, pair++)
  {
    if (pair < stmt.next_pair ||
        (from->table && from->table->s->tmp_table != NO_TMP_TABLE))
      continue;
    const TABLE_LIST *origin= from;
    for (auto earlier= sources.rbegin(); earlier != sources.rend(); ++earlier)
    {
      const TABLE_LIST *target= (*earlier)->next_local;
      if (same_table(target, {origin->db.str, origin->db.length},
                     {origin->table_name.str, origin->table_name.length}))
        origin= *earlier;
    }
    sources.push_back(from);
    if (same_table(origin, call.db, call.to))
      return true;
    if (!same_table(origin, call.db, call.from) && table_in_duckdb(thd, origin))
      return true;
  }
  return false;
}

static bool new_table_in_duckdb(THD *thd)
{
  const auto &create_info= thd->lex->create_info;
  if (create_info.like())
  {
    const TABLE_LIST *created= thd->lex->first_select_lex()->table_list.first;
    const TABLE_LIST *source= created ? created->next_local : nullptr;
    return source && source->table && source->table->file->ht == duckdb_hton;
  }
  if (thd->variables.enforced_table_plugin)
    return plugin_hton(thd->variables.enforced_table_plugin) == duckdb_hton;
  return (create_info.db_type ? create_info.db_type
                              : ha_default_handlerton(thd)) == duckdb_hton;
}

static bool copies_table(const myduck::TableRename &call)
{
  return duckdb::StringUtil::StartsWith(call.from, "#sql-alter") ||
         duckdb::StringUtil::StartsWith(call.from, "#sql-backup") ||
         duckdb::StringUtil::StartsWith(call.to, "#sql-backup");
}

static bool more_changes(THD *thd, const myduck::DdlStatement &stmt,
                         const myduck::TableRename &call)
{
  switch (thd->lex->sql_command) {
  case SQLCOM_RENAME_TABLE:
    return more_renames(thd, stmt, call);
  case SQLCOM_CREATE_TABLE:
    return new_table_in_duckdb(thd);
  default:
    return duckdb::StringUtil::StartsWith(call.to, "#sql-backup");
  }
}

static bool commits_itself(THD *thd, const myduck::TableRename &call)
{
  if (thd->lex->sql_command == SQLCOM_CREATE_TABLE)
    return true;
  return !get_duckdb_context(thd)->has_transaction() &&
         (thd->lex->sql_command == SQLCOM_RENAME_TABLE ||
          thd->lex->sql_command == SQLCOM_ALTER_TABLE || copies_table(call));
}

static int rename_in_statement(THD *thd, myduck::DdlStatement &stmt,
                               const DatabaseTableNames &old_t,
                               const DatabaseTableNames &new_t)
{
  using Statement= myduck::DdlStatement;
  auto *ctx= get_duckdb_context(thd);
  auto &con= ctx->get_connection();
  const myduck::TableRename call{old_t.db_name, old_t.table_name,
                                 new_t.table_name};
  std::string error_msg;

  const bool inverse=
      old_t.db_name == new_t.db_name &&
      std::any_of(stmt.calls.begin(), stmt.calls.end(),
                  [&](const myduck::TableRename &seen) {
                    return seen.db == call.db && seen.from == call.to &&
                           seen.to == call.from;
                  });
  if (stmt.state == Statement::FAILED)
  {
    if (inverse && thd->lex->sql_command == SQLCOM_CREATE_TABLE)
      end_ddl_statement(thd);
    return 0;
  }
  if (!next_rename_pair(thd, stmt, call) && inverse)
  {
    if (ctx->has_transaction())
    {
      stmt.uncommitted.clear();
      stmt.missing_key_indexes.clear();
      if (ctx->duckdb_trans_rollback(error_msg))
      {
        push_duckdb_query_error(error_msg);
        return HA_DUCKDB_RENAME_ERROR;
      }
      if (stmt.state == Statement::OPEN)
      {
        stmt.state= Statement::FAILED;
        if (thd->lex->sql_command == SQLCOM_CREATE_TABLE)
          end_ddl_statement(thd);
        return 0;
      }
    }
    const int error= undo_logged_rename(
        con, {myduck::change_log_table(stmt.log_id)}, call, false);
    if (!error && thd->lex->sql_command == SQLCOM_CREATE_TABLE)
      end_ddl_statement(thd);
    return error;
  }
  stmt.calls.push_back(call);

  auto fail= [&]() {
    std::string rollback_msg;
    stmt.uncommitted.clear();
    stmt.missing_key_indexes.clear();
    if (ctx->duckdb_trans_rollback(rollback_msg))
      sql_print_warning("DuckDB: rollback of a failed rename failed: %s",
                        rollback_msg.c_str());
    if (stmt.state == Statement::OPEN)
      stmt.state= Statement::FAILED;
    return HA_DUCKDB_RENAME_ERROR;
  };

  if (thd->lex->sql_command == SQLCOM_CREATE_TABLE)
  {
    auto log_con= myduck::DuckdbManager::CreateConnection();
    if (!log_con ||
        duckdb_run(*log_con,
                   myduck::change_log_write_query(
                       stmt.log_id, {{call.db, "", call.from}}, false)))
      return fail();
    stmt.keep_log();
  }
  if (ctx->duckdb_trans_begin(error_msg))
  {
    push_duckdb_query_error(error_msg);
    return fail();
  }
  try
  {
    /* A table with FOREIGN KEYs goes when the copy takes its place */
    const bool goes_later=
        thd->lex->sql_command != SQLCOM_CREATE_TABLE &&
        duckdb::StringUtil::StartsWith(call.to, "#sql-backup") &&
        myduck::has_foreign_keys(con, call.db, call.from);
    if (myduck::has_noted_foreign_keys(con, call.db, call.from))
    {
      /* Nothing has changed in this transaction yet, see above */
      if (ctx->duckdb_trans_rollback(error_msg) ||
          lock_changed_tables(thd, call.db, call.to) ||
          ctx->duckdb_trans_begin(error_msg))
      {
        if (!error_msg.empty())
          push_duckdb_query_error(error_msg);
        return fail();
      }
      if (replace_table(con, call.db, call.to, call.from))
        return fail();
    }
    else if (!goes_later &&
             rename_in_duckdb(thd, stmt, old_t, new_t,
                              renamed_again(thd, stmt, call.db, call.to)))
      return fail();
  }
  catch (const std::exception &e)
  {
    push_duckdb_query_error(duckdb::ErrorData(e).Message());
    return fail();
  }
  stmt.uncommitted.push_back(call);
  if (more_changes(thd, stmt, call))
    return 0;
  if (commit_ddl(thd, error_msg) ||
      (creates_with_rows(thd) && ctx->duckdb_trans_begin(error_msg)))
  {
    push_duckdb_query_error(error_msg);
    return fail();
  }
  return 0;
}

int ha_duckdb::rename_table(const char *from, const char *to)
{
  DBUG_ENTER("ha_duckdb::rename_table");
  THD *thd= ha_thd();

  DatabaseTableNames old_t(from);
  DatabaseTableNames new_t(to);
  if (!ddl_recovery_done)
    DBUG_RETURN(recover_rename(
        {old_t.db_name, old_t.table_name, new_t.table_name}));

  auto &stmt= begin_ddl_statement(thd);
  if (stmt.state == myduck::DdlStatement::NONE &&
      commits_itself(thd, {old_t.db_name, old_t.table_name, new_t.table_name}))
    stmt.state= myduck::DdlStatement::OPEN;
  if (stmt.state != myduck::DdlStatement::NONE)
  {
    register_with_server(thd);
    myduck::CdcStage::RetainBreak(old_t.db_name, old_t.table_name);
    myduck::CdcStage::RetainBreak(new_t.db_name, new_t.table_name);
    get_duckdb_context(thd)->fk_tables().clear();
    DBUG_RETURN(rename_in_statement(thd, stmt, old_t, new_t));
  }

  int ret= duckdb_register_trx(thd);
  if (ret)
    DBUG_RETURN(ret);

  /*
    When a rename of RENAME TABLE or CREATE OR REPLACE fails, the server
    renames the tables it already handled back (the DDL log undo), the failed
    one included, although
    nothing was renamed in DuckDB for it. Skip that undo call, or its failure
    replaces the real error. The pair is only valid for the statement that
    recorded it (query_id): ALTER ... RENAME TO has no undo and leaves it.
  */
  if (refused_rename.thd == thd && refused_rename.query_id == thd->query_id &&
      refused_rename.from == to && refused_rename.to == from)
  {
    refused_rename= {};
    DBUG_RETURN(0);
  }
  refused_rename= {};

  /* Every failure below leaves DuckDB unchanged: record it for the undo. */
  auto fail= [&]() {
    refused_rename= {thd, thd->query_id, from, to};
    return HA_DUCKDB_RENAME_ERROR;
  };

  myduck::CdcStage::RetainBreak(old_t.db_name, old_t.table_name);
  myduck::CdcStage::RetainBreak(new_t.db_name, new_t.table_name);
  get_duckdb_context(thd)->fk_tables().clear();

  const bool again=
      next_rename_pair(thd, stmt,
                       {old_t.db_name, old_t.table_name, new_t.table_name}) &&
      renamed_again(thd, stmt, new_t.db_name, new_t.table_name);
  if (rename_in_duckdb(thd, stmt, old_t, new_t, again))
    DBUG_RETURN(fail());
  DBUG_RETURN(0);
}

int ha_duckdb::truncate()
{
  DBUG_ENTER("ha_duckdb::truncate");
  THD *thd= ha_thd();

  int ret= duckdb_register_trx(thd);
  if (ret)
    DBUG_RETURN(ret);

  std::string schema_name(table->s->db.str, table->s->db.length);
  std::string table_name(table->s->table_name.str,
                         table->s->table_name.length);
  myduck::CdcStage::RetainBreak(schema_name, table_name);

  std::ostringstream query;
  query << "TRUNCATE TABLE " << quote_duckdb_identifier(schema_name) << "."
        << quote_duckdb_identifier(table_name) << ";";

  auto *ctx= get_duckdb_context(thd);
  auto query_result= myduck::duckdb_query(ctx->get_connection(), query.str());

  if (query_result->HasError())
  {
    report_duckdb_error(thd, query_result->GetError(),
                        HA_DUCKDB_TRUNCATE_TABLE_ERROR);
    DBUG_RETURN(HA_DUCKDB_TRUNCATE_TABLE_ERROR);
  }

  const std::string sequence=
      autoinc_sequence_of(thd, schema_name, table_name);
  if (!sequence.empty())
    query_result= myduck::duckdb_query(
        ctx->get_connection(),
        "SELECT setval(" + sequence_literal(schema_name, sequence) +
            ", 1, false)");
  if (query_result->HasError())
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_TRUNCATE_TABLE_ERROR,
             query_result->GetError().c_str(), "DuckDB");
    DBUG_RETURN(HA_DUCKDB_TRUNCATE_TABLE_ERROR);
  }
  share->forget_ids();

  DBUG_RETURN(finish_own_transaction(thd, 0));
}

/* ----- ALTER TABLE (inplace) ----- */

static inline bool database_changed(const char *old_schema,
                                    const char *new_schema)
{
  return strcasecmp(old_schema, new_schema) != 0;
}

/**
  The server lets others write while it copies the rows to another engine, and
  applies their changes to the copy. It can do so before DuckDB refuses their
  COMMIT. This lock stays when the server gives up its own.
*/
static bool keep_out_writers(THD *thd, const TABLE *table)
{
  if (thd->lex->alter_info.requested_lock == Alter_info::ALTER_TABLE_LOCK_NONE &&
      !myduck::thd_is_replication_applier(thd))
  {
    my_error(ER_ALTER_OPERATION_NOT_SUPPORTED_REASON, MYF(0), "LOCK=NONE",
             "DUCKDB", "LOCK=SHARED");
    return true;
  }
  MDL_request request;
  MDL_REQUEST_INIT(&request, MDL_key::TABLE, table->s->db.str,
                   table->s->table_name.str, MDL_SHARED_NO_WRITE,
                   MDL_TRANSACTION);
  return thd->mdl_context.acquire_lock(&request,
                                       thd->variables.lock_wait_timeout);
}

bool ha_duckdb::can_switch_engines()
{
  DBUG_ENTER("ha_duckdb::can_switch_engines");
  THD *thd= ha_thd();

  /*
    ALTER does not have its lock yet, and must read the rows that others commit
    until then: do not keep the snapshot of this look.
  */
  struct OwnTransaction
  {
    myduck::DuckdbThdContext &ctx;
    const bool own= !ctx.has_transaction();
    ~OwnTransaction()
    {
      std::string error;
      if (own && ctx.duckdb_trans_rollback(error))
        sql_print_warning("DuckDB: rollback failed: %s", error.c_str());
    }
  } transaction{*get_duckdb_context(thd)};

  if (duckdb_register_trx(thd))
    DBUG_RETURN(false);

  std::string schema(table->s->db.str, table->s->db.length);
  std::string name(table->s->table_name.str, table->s->table_name.length);
  const std::string schema_cond=
      " lower(schema_name)=" + duckdb_lower_literal(schema);

  /* A child, or a parent that another table references. */
  std::vector<int64_t> counts(1);
  if (duckdb_query_counts(
          thd,
          "SELECT count(*) FROM duckdb_constraints() WHERE "
          "constraint_type='FOREIGN KEY' AND" + schema_cond +
              " AND (lower(table_name)=" + duckdb_lower_literal(name) +
              " OR lower(referenced_table)=" + duckdb_lower_literal(name) + ")",
          &counts))
    DBUG_RETURN(false);
  if (counts[0] > 0)
  {
    /* The first error stays the statement's status, so this one is shown. */
    my_printf_error(ER_ALTER_OPERATION_NOT_SUPPORTED,
                    "DuckDB: cannot change the engine of '%s': it is the "
                    "child or the referenced parent of a FOREIGN KEY",
                    MYF(0), name.c_str());
    DBUG_RETURN(false);
  }
  DBUG_RETURN(!keep_out_writers(thd, table));
}

static bool is_in_key(const TABLE *table, const Field *field)
{
  const uint key= table->s->primary_key;
  if (key == MAX_KEY)
    return false;
  const KEY &pk= table->key_info[key];
  for (uint i= 0; i < pk.user_defined_key_parts; i++)
    if (pk.key_part[i].field->field_index == field->field_index)
      return true;
  return false;
}

/**
  Whether every value of the old column has the same value in the new one, so
  that DuckDB can change the type. MariaDB rounds, cuts and refuses other values
  in its own way, which also depends on sql_mode and on the time zone. In strict
  mode both refuse a number that is out of range.
*/
static bool keeps_values(THD *thd, const Field *from, const Field *to,
                         bool strict)
{
  const auto *type= from->type_handler(), *new_type= to->type_handler();
  const auto is_integer= [](const Field *field) {
    return field->result_type() == INT_RESULT &&
           field->cmp_type() == INT_RESULT && field->type() != MYSQL_TYPE_BIT &&
           field->type() != MYSQL_TYPE_YEAR;
  };
  const auto is_text= [](const Field *field) {
    return field->has_charset() &&
           (field->real_type() == MYSQL_TYPE_VARCHAR ||
            field->real_type() == MYSQL_TYPE_STRING ||
            field->real_type() == MYSQL_TYPE_BLOB);
  };

  if (is_integer(from) && to->type() == MYSQL_TYPE_DOUBLE)
    return to->decimals() == NOT_FIXED_DEC && !to->is_unsigned();
  if (is_integer(from) && is_integer(to))
    /* DuckDB stores a MEDIUMINT as INTEGER and does not know its range */
    return (strict && to->type() != MYSQL_TYPE_INT24) ||
           (from->is_unsigned() == to->is_unsigned()
                ? from->pack_length() <= to->pack_length()
                : from->is_unsigned() &&
                      from->pack_length() < to->pack_length());

  if (is_text(from) && is_text(to))
  {
    const std::string old_cs(from->charset()->cs_name.str),
        new_cs(to->charset()->cs_name.str);
    const auto characters= [](const Field *field) {
      return field->real_type() == MYSQL_TYPE_BLOB
                 ? field->field_length
                 : field->field_length / field->charset()->mbmaxlen;
    };
    const bool pads=
        thd->variables.sql_mode & MODE_PAD_CHAR_TO_FULL_LENGTH;
    return (old_cs == new_cs || old_cs == "ascii" || new_cs == "utf8mb4") &&
           (from->real_type() == MYSQL_TYPE_STRING
                ? !pads || to->real_type() == MYSQL_TYPE_STRING
                : to->real_type() != MYSQL_TYPE_STRING) &&
           (to->real_type() == MYSQL_TYPE_BLOB
                ? from->field_length <= to->field_length
                : characters(from) <= characters(to));
  }

  if (type != new_type)
    return false;
  if (from->real_type() == MYSQL_TYPE_NEWDECIMAL)
  {
    const uint digits= static_cast<const Field_new_decimal *>(from)->precision,
               new_digits=
                   static_cast<const Field_new_decimal *>(to)->precision;
    return from->is_unsigned() == to->is_unsigned() && new_digits <= 38 &&
           from->decimals() <= to->decimals() &&
           digits - from->decimals() <= new_digits - to->decimals();
  }
  return from->cmp_type() == TIME_RESULT && from->decimals() <= to->decimals();
}

/** Whether MariaDB has to copy the rows to get the values it would give */
static bool changes_values(THD *thd, const TABLE *table,
                           const TABLE *altered_table,
                           const Alter_inplace_info *ha_alter_info)
{
  Alter_info *alter_info= ha_alter_info->alter_info;
  const bool strict= thd->is_strict_mode() && !ha_alter_info->ignore;
  List_iterator<Create_field> it(alter_info->create_list);
  std::string nulls;
  for (uint i= 0; const Create_field *column= it++; i++)
  {
    const Field *old= column->field, *field= altered_table->field[i];
    /* DuckDB makes one change after the other */
    for (Field **other= table->field; *other; other++)
      if (*other != old &&
          !strcasecmp((*other)->field_name.str, field->field_name.str))
        return true;
    if ((field->flags & AUTO_INCREMENT_FLAG) &&
        (!old || !(old->flags & AUTO_INCREMENT_FLAG)))
      return true;
    if (!old)
      continue;
    if (!old->is_equal(*column) &&
        ((field->flags & AUTO_INCREMENT_FLAG) || field->check_constraint ||
         is_in_key(table, old) ||
         !keeps_values(thd, old, field, strict)))
      return true;
    if (!(old->flags & NOT_NULL_FLAG) && (field->flags & NOT_NULL_FLAG))
      nulls+= (nulls.empty() ? "" : " OR ") +
              quote_duckdb_identifier(old->field_name.str) + " IS NULL";
  }
  if (nulls.empty())
    return false;
  if (!strict)
    return true;
  auto found= myduck::duckdb_query(
      get_duckdb_context(thd)->get_connection(),
      "SELECT 1 FROM " +
          quote_duckdb_identifier(
              std::string(table->s->db.str, table->s->db.length)) +
          "." +
          quote_duckdb_identifier(std::string(table->s->table_name.str,
                                              table->s->table_name.length)) +
          " WHERE " + nulls + " LIMIT 1");
  if (found->HasError())
    return true;
  auto chunk= found->Fetch();
  return chunk && chunk->size();
}

/**
  Whether DuckDB refuses the ALTER because of a FOREIGN KEY: a parent only gets
  new columns and defaults, a child keeps the columns of its keys. May throw.
*/
static bool changes_foreign_key(THD *thd, const TABLE *table,
                                const Alter_inplace_info *ha_alter_info)
{
  std::set<std::string> changed;
  bool adds_not_null= false;
  for (Field **field= table->field; *field; field++)
    changed.insert(duckdb::StringUtil::Lower((*field)->field_name.str));
  List_iterator<Create_field> it(ha_alter_info->alter_info->create_list);
  while (const Create_field *column= it++)
  {
    const Field *old= column->field;
    if (!old)
      adds_not_null|= column->flags & NOT_NULL_FLAG;
    else if (old->is_equal(*column) &&
             !((old->flags ^ column->flags) & NOT_NULL_FLAG) &&
             !strcmp(old->field_name.str, column->field_name.str))
      changed.erase(duckdb::StringUtil::Lower(old->field_name.str));
  }
  if (changed.empty() && !adds_not_null)
    return false;

  auto &con= get_duckdb_context(thd)->get_connection();
  const DatabaseTableNames dt(table->s->normalized_path.str);
  if (!myduck::dependent_tables(con, dt.db_name, dt.table_name).empty())
    return true;
  for (const auto &column :
       myduck::foreign_key_columns(con, dt.db_name, dt.table_name, true))
    if (changed.count(duckdb::StringUtil::Lower(column)))
      return true;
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

  /* FORCE stores the table in the way that this version does */
  if (ha_alter_info->alter_info->flags & ALTER_RECREATE)
    DBUG_RETURN(HA_ALTER_INPLACE_NOT_SUPPORTED);

  /* MariaDB has to compute the generated columns of all rows again */
  if ((table->vfield || altered_table->vfield) &&
      (ha_alter_info->handler_flags &
       (ALTER_ADD_VIRTUAL_COLUMN | ALTER_ADD_STORED_GENERATED_COLUMN |
        ALTER_VIRTUAL_COLUMN_TYPE | ALTER_STORED_COLUMN_TYPE |
        ALTER_COLUMN_TYPE_CHANGE_BY_ENGINE | ALTER_VIRTUAL_GCOL_EXPR |
        ALTER_STORED_GCOL_EXPR)))
    DBUG_RETURN(HA_ALTER_INPLACE_NOT_SUPPORTED);

  /* The server checks a new constraint only for rows that it copies */
  if ((ha_alter_info->alter_info->flags | ha_alter_info->handler_flags) &
      ALTER_ADD_CHECK_CONSTRAINT)
    DBUG_RETURN(HA_ALTER_INPLACE_NOT_SUPPORTED);

  if (changes_values(ha_thd(), table, altered_table, ha_alter_info))
    DBUG_RETURN(HA_ALTER_INPLACE_NOT_SUPPORTED);

  try
  {
    if (changes_foreign_key(ha_thd(), table, ha_alter_info))
      DBUG_RETURN(HA_ALTER_INPLACE_NOT_SUPPORTED);
  }
  catch (const std::exception &e)
  {
    push_duckdb_query_error(duckdb::ErrorData(e).Message());
    DBUG_RETURN(HA_ALTER_ERROR);
  }

  if (!AddColumnConvertor::has_constant_values(altered_table,
                                               ha_alter_info->alter_info))
    DBUG_RETURN(HA_ALTER_INPLACE_NOT_SUPPORTED);

  if (ha_alter_info->handler_flags &
      (ALTER_ADD_PK_INDEX | ALTER_DROP_PK_INDEX))
    DBUG_RETURN(HA_ALTER_INPLACE_NOT_SUPPORTED);

  /*
    DuckDB indexes address table columns by position and are not rebuilt by
    ALTER TABLE, so DuckDB refuses to drop a column that stands before an
    indexed one. The only index of a table is the one enforcing its primary
    key; rebuild the table when such a column is dropped.
  */
  if ((ha_alter_info->handler_flags & ALTER_DROP_COLUMN) &&
      table->s->primary_key != MAX_KEY)
  {
    const KEY &pk= table->key_info[table->s->primary_key];
    uint last_key_field= 0;
    for (uint i= 0; i < pk.user_defined_key_parts; i++)
      last_key_field= std::max<uint>(last_key_field,
                                     pk.key_part[i].field->field_index);
    for (Field **field= table->field; *field; field++)
    {
      if (((*field)->flags & FIELD_IS_DROPPED) &&
          (*field)->field_index < last_key_field)
        DBUG_RETURN(HA_ALTER_INPLACE_NOT_SUPPORTED);
    }
  }

  /* Reject ALTER on tables without PK when require_primary_key is ON */
  if (myduck::require_primary_key && table->s->primary_key == MAX_KEY)
  {
    my_error(ER_REQUIRES_PRIMARY_KEY, MYF(0));
    DBUG_RETURN(HA_ALTER_ERROR);
  }

  if (ha_alter_info->alter_info->flags & ALTER_ADD_FOREIGN_KEY)
  {
    report_add_foreign_key_unsupported();
    DBUG_RETURN(HA_ALTER_ERROR);
  }

  /*
    A rename together with an in-place change would run the change in DuckDB
    and only then hit the refusal in rename_table(), leaving the .frm and
    DuckDB out of step after the statement rollback. Refuse it up front.
  */
  if (ha_alter_info->alter_info->flags & ALTER_RENAME)
  {
    int64_t as_child= 0, as_parent= 0;
    std::string db(table->s->db.str, table->s->db.length);
    std::string name(table->s->table_name.str, table->s->table_name.length);
    THD *thd= ha_thd();
    if (duckdb_fk_count(thd, db, name, true, {}, &as_child) ||
        duckdb_fk_count(thd, db, name, false, {}, &as_parent))
      DBUG_RETURN(HA_ALTER_ERROR);
    if (as_child > 0 || as_parent > 0)
    {
      my_printf_error(ER_ALTER_OPERATION_NOT_SUPPORTED,
                      "DuckDB: cannot rename '%s': it takes part in a "
                      "FOREIGN KEY",
                      MYF(0), name.c_str());
      DBUG_RETURN(HA_ALTER_ERROR);
    }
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
  register_with_server(thd);
  const bool renames= ha_alter_info->alter_info->flags & ALTER_RENAME;
  std::string error_msg;
  if (renames && get_duckdb_context(thd)->duckdb_trans_rollback(error_msg))
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC, error_msg.c_str(),
             "DuckDB");
    DBUG_RETURN(true);
  }

  auto con= myduck::DuckdbManager::CreateConnection();
  if (!con)
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC,
             "DuckDB connection is not available", "DuckDB");
    DBUG_RETURN(true);
  }
  /*
    Not in the transaction of the session: it ends later, and DuckDB cannot
    replay a change of a sequence that is dropped before it is committed.
  */
  if (table->found_next_number_field)
    return_ids(*con);

  ulonglong handler_flags= ha_alter_info->handler_flags;
  ulonglong sql_flags= ha_alter_info->alter_info->flags;

  using DDL_convertor= std::unique_ptr<AlterTableConvertor>;
  using DDL_convertors= std::vector<DDL_convertor>;
  DDL_convertor convertor;
  DDL_convertors convertors;

  std::string schema_name(table->s->db.str, table->s->db.length);
  std::string table_name(table->s->table_name.str,
                         table->s->table_name.length);
  myduck::CdcStage::RetainBreak(schema_name, table_name);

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
  if (handler_flags & ALTER_ADD_PK_INDEX)
  {
    convertor= std::make_unique<ChangeColumnForPrimaryKeyConvertor>(
        schema_name, table_name, altered_table);
    convertors.push_back(std::move(convertor));
  }

  const HA_CREATE_INFO *create_info= ha_alter_info->create_info;
  const Field *autoinc_field= find_autoinc_field(altered_table);
  const bool sets_next_id=
      (create_info->used_fields & HA_CREATE_USED_AUTO) &&
      create_info->auto_increment_value && autoinc_field;

  if (convertors.empty() && !renames && !sets_next_id)
    DBUG_RETURN(false);

  try
  {
    if (lock_own_parents(thd, *con, schema_name, table_name,
                         MDL_SHARED_UPGRADABLE))
      DBUG_RETURN(true);
  }
  catch (const std::exception &e)
  {
    push_duckdb_query_error(duckdb::ErrorData(e).Message());
    DBUG_RETURN(true);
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

  if (statements.empty() && !renames && !sets_next_id)
    DBUG_RETURN(false);

  /* A single MariaDB ALTER TABLE can produce multiple DuckDB statements.
     Execute the generated operations atomically on a dedicated connection. */
  std::string pk_exprs;
  if (get_pk_index_exprs(*con, schema_name, table_name, pk_exprs))
    DBUG_RETURN(true);
  if (!pk_exprs.empty())
  {
    statements.insert(statements.begin(),
                      pk_index_drop_stmt(schema_name, table_name));
    statements.push_back(pk_index_create_stmt(schema_name, table_name,
                                              pk_index_exprs(altered_table)));
  }

  const bool drops_autoinc=
      find_autoinc_field(table) && !find_autoinc_field(altered_table);
  std::string sequence, seq_error;
  if (drops_autoinc &&
      find_table_sequence(*con, schema_name, table_name, sequence, seq_error))
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC, seq_error.c_str(),
             "DuckDB");
    DBUG_RETURN(true);
  }

  if (sets_next_id)
  {
    if (create_info->auto_increment_value > (ulonglong) LONGLONG_MAX)
    {
      my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC,
               "AUTO_INCREMENT is limited to 9223372036854775807", "DuckDB");
      DBUG_RETURN(true);
    }
    if (find_table_sequence(*con, schema_name, table_name, sequence, seq_error))
    {
      my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC, seq_error.c_str(),
               "DuckDB");
      DBUG_RETURN(true);
    }
    if (!sequence.empty())
      statements.push_back(
          "SELECT setval(" + sequence_literal(schema_name, sequence) +
          ", least(9223372036854775807, greatest(" +
          std::to_string(create_info->auto_increment_value) + ", (" +
          highest_id_query(schema_name, table_name, autoinc_field) +
          ") + 1))::BIGINT, false)");
    share->forget_ids();
  }

  auto &stmt= begin_ddl_statement(thd);
  stmt.keep_log();
  statements.push_back(myduck::change_log_write_query(
      stmt.log_id, {{schema_name, table_name, ""}}, true));
  if (renames)
    statements.push_back(myduck::change_log_write_query(
        stmt.log_id,
        {{schema_name, table_name,
          std::string(thd->lex->name.str, thd->lex->name.length)}},
        false));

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

  if (drops_autoinc &&
      drop_table_sequence(*con, schema_name, table_name, sequence, seq_error))
  {
    myduck::duckdb_query(*con, "ROLLBACK");
    my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC, seq_error.c_str(),
             "DuckDB");
    DBUG_RETURN(true);
  }

  query_result= myduck::duckdb_query(*con, "COMMIT");
  if (query_result->HasError())
  {
    std::string error= query_result->GetError();
    bool has_trx= false;
    try
    {
      has_trx= con->HasActiveTransaction();
    }
    catch (...)
    {
    }
    if (has_trx)
      myduck::duckdb_query(*con, "ROLLBACK");
    my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC, error.c_str(), "DuckDB");
    DBUG_RETURN(true);
  }

  myduck::note_replaced_table(schema_name, table_name);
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

static MYSQL_SYSVAR_BOOL(use_direct_io, myduck::global_use_dio,
                         PLUGIN_VAR_READONLY | PLUGIN_VAR_RQCMDARG,
                         "Use Direct I/O for DuckDB data files", NULL, NULL,
                         FALSE);

static MYSQL_SYSVAR_BOOL(scheduler_process_partial,
                         myduck::global_scheduler_process_partial,
                         PLUGIN_VAR_RQCMDARG,
                         "Partially process tasks before rescheduling", NULL,
                         myduck::update_scheduler_process_partial_cb, TRUE);

static MYSQL_SYSVAR_ULONGLONG(checkpoint_threshold,
                              myduck::checkpoint_threshold,
                              PLUGIN_VAR_RQCMDARG,
                              "DuckDB WAL checkpoint threshold in bytes", NULL,
                              myduck::update_checkpoint_threshold_cb,
                              268435456, 0, ULONGLONG_MAX, 1024);

static MYSQL_SYSVAR_STR(disabled_compression_methods,
                        myduck::disabled_compression_methods,
                        PLUGIN_VAR_READONLY | PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_MEMALLOC,
                        "Comma-separated DuckDB compression methods to disable for new row groups, e.g. dict_fsst,fsst",
                        NULL, NULL, "");

static MYSQL_SYSVAR_BOOL(use_double_for_decimal,
                         myduck::use_double_for_decimal, PLUGIN_VAR_RQCMDARG,
                         "Store DECIMAL columns with more than 38 digits as "
                         "DOUBLE, which keeps about 15 digits. OFF stores "
                         "them exactly, up to 38 digits, or as text if the "
                         "scale is above 18", NULL, NULL, FALSE);

static MYSQL_SYSVAR_BOOL(require_primary_key, myduck::require_primary_key,
                         PLUGIN_VAR_RQCMDARG,
                         "Require primary key for DuckDB tables", NULL, NULL,
                         TRUE);

static MYSQL_SYSVAR_BOOL(ignore_pk, myduck::ignore_pk, PLUGIN_VAR_RQCMDARG,
                         "Omit PRIMARY KEY constraints from generated DuckDB DDL",
                         NULL, NULL, FALSE);

static MYSQL_SYSVAR_ULONGLONG(appender_allocator_flush_threshold,
                              myduck::appender_allocator_flush_threshold,
                              PLUGIN_VAR_RQCMDARG,
                              "Flush appender allocator when batch memory "
                              "reaches this threshold",
                              NULL, myduck::update_appender_flush_threshold_cb,
                              67108864, 0, ULONGLONG_MAX, 1024);

static MYSQL_SYSVAR_ENUM(
    commit_error_action, commit_error_action, PLUGIN_VAR_RQCMDARG,
    "What to do when DuckDB has committed a transaction and the binary log or "
    "another engine cannot. WARNING keeps it in DuckDB only and names the tables, "
    "which need to be loaded again. ABORT_SERVER stops the server, and the next "
    "start rolls the transaction back in DuckDB",
    NULL, NULL, COMMIT_ERROR_WARNING, &commit_error_action_typelib);

static MYSQL_SYSVAR_SET(log_options, myduck::duckdb_log_options,
                        PLUGIN_VAR_RQCMDARG, "DuckDB operation types to log",
                        NULL, NULL, 0, &myduck::log_options_typelib);

/* ---- Session variables (propagated per-connection) ---- */

static MYSQL_THDVAR_ULONGLONG(merge_join_threshold, PLUGIN_VAR_RQCMDARG,
                              "Row count threshold to prefer merge join", NULL,
                              NULL, 4611686018427387904ULL, 0,
                              4611686018427387904ULL, 0);

static MYSQL_THDVAR_ULONG(
    lock_wait_timeout, PLUGIN_VAR_RQCMDARG,
    "How many seconds an UPDATE or DELETE outside a transaction, which DuckDB "
    "runs as one statement, waits for transactions that have changed the same "
    "rows. One that MariaDB runs row by row does not wait",
    NULL, NULL, 50, 0, 31536000, 0);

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
                         "In cross-engine joins, always read non-DuckDB tables "
                         "in the transaction of the session, without conditions "
                         "and indexes. When OFF, this happens only for tables "
                         "of an engine that the transaction has written to",
                         NULL, NULL, FALSE);

/* ---- THDVAR accessor functions (used from duckdb_context.cc) ---- */

namespace myduck
{

ulonglong get_thd_merge_join_threshold(THD *thd)
{
  return THDVAR(thd, merge_join_threshold);
}

ulong get_thd_lock_wait_timeout(THD *thd)
{
  return THDVAR(thd, lock_wait_timeout);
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
    MYSQL_SYSVAR(use_direct_io), MYSQL_SYSVAR(scheduler_process_partial),
    MYSQL_SYSVAR(checkpoint_threshold), MYSQL_SYSVAR(disabled_compression_methods),
    MYSQL_SYSVAR(use_double_for_decimal),
    MYSQL_SYSVAR(require_primary_key), MYSQL_SYSVAR(ignore_pk),
    MYSQL_SYSVAR(appender_allocator_flush_threshold),
    MYSQL_SYSVAR(log_options), MYSQL_SYSVAR(commit_error_action),
    /* Session proxy */
    MYSQL_SYSVAR(lock_wait_timeout), MYSQL_SYSVAR(merge_join_threshold), MYSQL_SYSVAR(force_no_collation),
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
    "Run CHECKPOINT (with argument 1 wait for running write transactions "    \
    "first) and report the database file size before and after")              \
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
    &duckdb_engine_api,
    "DUCKDB",
    "drrtuy,lfedorov",
    "DuckDB storage engine",
    PLUGIN_LICENSE_GPL,
    duckdb_init_func,              /* Plugin Init */
    duckdb_deinit_func,            /* Plugin Deinit */
    PLUGIN_HEX_VERSION,            /* version number (2.0) */
    duckdb_status_variables,       /* status variables */
    duckdb_system_variables,       /* system variables */
    PLUGIN_VERSION DUCKDB_PLUGIN_API_TAG, /* string version */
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
