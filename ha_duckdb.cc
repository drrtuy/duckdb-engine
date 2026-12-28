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
#include "duckdb_manager.h"

#include <atomic>
#include <chrono>
#include <thread>
#include "sql_class.h"
#include "log.h"
#include "sql_table.h"
#include "sql_acl.h"
#include "sql_parse.h"
#include "key.h"

#include "duckdb_manager.h"
#include "dt_stage.h"
#include "duckdb_charset_collation.h"
#include "duckdb_context.h"
#include "duckdb_query.h"
#include "duckdb_config.h"
#include "sql_update.h"
#include "sql_select.h"
#include "filesort.h"
#include "sql_sort.h"
#include "filesort_utils.h"
#include "duckdb_foreign_key.h"
#include "duckdb_autoinc.h"
#include "duckdb_row_claims.h"
#include "duckdb_checkpoint.h"
#include "duckdb_foreign_key_tables.h"
#include "duckdb_types.h"
#include "duckdb_names.h"
#include "duckdb_select.h"
#include "ddl_convertor.h"
#include "dml_convertor.h"
#include "row_helpers.h"
#include "ha_duckdb_pushdown.h"
#include "ha_duckdb_quack.h"
#include "duckdb_plugin_api.h"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/sequence_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/index_catalog_entry.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parser/constraints/unique_constraint.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/table_filter_set.hpp"
#include "duckdb/storage/data_table.hpp"
#include "duckdb/execution/index/art/art_operator.hpp"
#include "duckdb/execution/index/art/art_key.hpp"
#include "duckdb/execution/index/art/art.hpp"
#include "duckdb/storage/table/index_entry.hpp"
#include "duckdb/storage/table/table_index_list.hpp"
#include "duckdb/storage/table/data_table_info.hpp"
#include "duckdb/transaction/local_storage.hpp"
#include "duckdb/storage/statistics/numeric_stats.hpp"
#include "duckdb/storage/table/row_group.hpp"
#include "duckdb/storage/table/row_group_segment_tree.hpp"
#include "duckdb/storage/table/scan_state.hpp"
#include "duckdb/transaction/duck_transaction.hpp"
#include "duckdb/transaction/duck_transaction_manager.hpp"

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
static const ulonglong autoinc_min_block= 8;
static const ulonglong autoinc_max_block= 16384;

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
  if (reads || (ctx->has_buffered_rows() &&
                (myduck::CdcStage::Active() ||
                 (thd->rgi_slave && myduck::thd_is_row_injection(thd)))))
    return 0;
  std::string error_msg;
  if (!ctx->undo_statement(error_msg))
    return 0;
  my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC, error_msg.c_str(), "DuckDB");
  return 1;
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
      report_batch_error(current_thd, error_msg,
                         HA_DUCKDB_APPEND_ERROR);
      return 1;
    }
  }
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
      report_batch_error(current_thd, error_msg,
                         HA_DUCKDB_APPEND_ERROR);
      ctx->duckdb_trans_rollback(error_msg);
      return 1;
    }

    if (ctx->duckdb_trans_commit(error_msg))
    {
      if (thd->killed)
        thd->send_kill_message();
      else
        my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC, error_msg.c_str(),
                 "DuckDB");
      ctx->duckdb_trans_rollback(error_msg);
      return 1;
    }
  }
  else
    get_duckdb_context(thd)->end_statement(
        thd->ha_data[duckdb_hton->slot].ha_info[0].is_trx_read_write());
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
    if (ctx->duckdb_trans_rollback(error_msg))
    {
      my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC, error_msg.c_str(), "DuckDB");
      return 1;
    }
  }
  else
    return undo_statement(thd);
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

static int duckdb_register_trx(THD *thd)
{
  auto *ctx= get_duckdb_context(thd);
  if (!ctx->has_transaction())
  {
    ctx->set_begin_query(thd->query_id);
    myduck::let_checkpoint_go_first([thd] { return thd->killed != 0; });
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

static void duckdb_drop_database(handlerton *hton, char *path)
{
  THD *thd= current_thd;
  DBUG_ENTER("duckdb_drop_database");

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

/* ----- Handlerton init ----- */

static int duckdb_discover_table_existence(handlerton *, const char *db,
                                           const char *table_name);

static int duckdb_check_version(handlerton *, const char *path,
                                const LEX_CUSTRING *version, ulonglong);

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
  duckdb_hton->recover= duckdb_recover;
  duckdb_hton->commit_by_xid= duckdb_commit_or_rollback_by_xid;
  duckdb_hton->rollback_by_xid= duckdb_commit_or_rollback_by_xid;
  duckdb_hton->close_connection= duckdb_close_connection;
  duckdb_hton->kill_query= duckdb_kill_query;
  duckdb_hton->drop_database= duckdb_drop_database;
  duckdb_hton->discover_table_existence= duckdb_discover_table_existence;
  duckdb_hton->check_version= duckdb_check_version;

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
  duckdb::shared_ptr<duckdb::StorageLockKey> row_ids_lock;
  bool keeps_row_ids= false;
  std::vector<Field *> fields;
  /** Row ids of all rows that can match, in order; used if filtered is set */
  std::vector<int64_t> row_ids;
  bool filtered= false;
  /** If the rows are few, how many to read by row id at a time; else 0 */
  size_t rows_at_a_time= 0;
  size_t rows_read= 0;
  duckdb::unique_ptr<duckdb::QueryResult> matches;
};

struct ha_duckdb::RowSource
{
  duckdb::shared_ptr<duckdb::DataTable> storage;
  duckdb::shared_ptr<duckdb::StorageLockKey> row_ids_lock;
  duckdb::vector<duckdb::StorageIndex> columns;
  duckdb::DataChunk row;
  std::vector<Field *> fields;
};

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

  DBUG_RETURN(0);
}

int ha_duckdb::close(void)
{
  DBUG_ENTER("ha_duckdb::close");
  rnd_end();
  m_row_source.reset();
  DBUG_RETURN(0);
}

/* ----- DML helpers ----- */

static int execute_dml(THD *thd, DMLConvertor *convertor,
                       bool must_change_one_row= false)
{
  if (convertor->check())
    return HA_DUCKDB_DML_ERROR;

  auto query= convertor->translate();
  auto *ctx= get_duckdb_context(thd);
  auto query_result= myduck::duckdb_query(ctx->get_connection(), query);

  if (query_result->HasError())
  {
    report_duckdb_error(current_thd, query_result->GetError(),
                        HA_DUCKDB_DML_ERROR);
    return HA_DUCKDB_DML_ERROR;
  }

  ctx->statement_wrote();
  if (must_change_one_row)
  {
    auto changed= query_result->Fetch();
    if (!changed || !changed->size() ||
        changed->GetValue(0, 0).GetValue<int64_t>() != 1)
    {
      my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_DML_ERROR,
               "the row with the duplicate key could not be changed alone",
               "DuckDB");
      return HA_DUCKDB_DML_ERROR;
    }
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

static bool table_in_foreign_key(THD *thd, TABLE *table, bool *in_fk);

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

static bool has_only_integer_key(const TABLE *table)
{
  uint unique= 0;
  for (uint i= 0; i < table->s->keys; i++)
    unique+= (table->key_info[i].flags & HA_NOSAME) != 0;
  return unique == 1 && table->s->primary_key == 0 &&
         table->key_info[0].user_defined_key_parts == 1 &&
         is_integer_field(table->key_info[0].key_part[0].field);
}

static bool reports_duplicates(THD *thd, const TABLE *table)
{
  return !myduck::thd_is_row_injection(thd) && !myduck::CdcStage::Active() &&
         thd_sql_command(thd) != SQLCOM_ALTER_TABLE &&
         has_only_integer_key(table);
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
      report_batch_error(current_thd, error_msg,
                         HA_DUCKDB_APPEND_ERROR);
      return HA_DUCKDB_APPEND_ERROR;
    }
    ctx->start_statement();
    *batch_state= myduck::BatchState::NOT_IN_BATCH;
    return 0;
  }

  *batch_state= ctx->get_batch_state();

  const bool replaces=
      thd->lex->duplicates == DUP_REPLACE && !reports_duplicates(thd, table);
  const bool in_order=
      myduck::thd_is_row_injection(thd) || myduck::CdcStage::Active();
  const bool switches_order=
      !replaces && ctx->switches_order(table, in_order);
  ctx->set_rows_order(in_order, replaces);

  if (*batch_state == myduck::BatchState::IN_INSERT_ONLY_BATCH &&
      !insert_only)
  {
    std::string error_msg;
    if (ctx->flush_appenders(error_msg))
    {
      report_batch_error(current_thd, error_msg,
                         HA_DUCKDB_APPEND_ERROR);
      return HA_DUCKDB_APPEND_ERROR;
    }
    *batch_state= myduck::BatchState::UNDEFINED;
  }
  else if (switches_order && ctx->rewrite_table(table))
    return HA_DUCKDB_APPEND_ERROR;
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
    report_batch_error(thd, error, HA_DUCKDB_APPEND_ERROR);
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

struct ha_duckdb::DuplicateRow
{
  std::vector<Field *> fields;
  duckdb::unique_ptr<duckdb::DataChunk> row;
  std::vector<String> blobs;
};

struct ha_duckdb::KeyFilter
{
  static constexpr size_t BITS_PER_KEY= 24;
  static constexpr uint PROBES= 7;
  static constexpr size_t BLOCK_WORDS= 8;
  /* Filling takes about this long for a row of the table */
  static constexpr double FILL_MICROSECONDS= 0.2;
  static constexpr ulonglong MAX_ROWS= 50 * 1000 * 1000;

  std::vector<uint64_t> bits;
  ulonglong rows= 0;
  ulonglong capacity= 0;
  ulonglong table_rows= ULONGLONG_MAX;
  ulonglong query_microseconds= 0;
  bool usable= true;
  longlong highest= 0;
  bool ordered= false;

  static longlong ordinal(const Field *field, ulonglong value)
  {
    return longlong(field->is_unsigned() ? value ^ (1ULL << 63) : value);
  }

  bool above_highest(Field *field)
  {
    const longlong next= ordinal(field, field->val_int());
    const bool above= ordered && next > highest;
    highest= std::max(highest, next);
    return above;
  }

  template <typename VISITOR>
  bool visit(const TABLE *table, VISITOR visitor)
  {
    const uint64_t blocks= bits.size() / BLOCK_WORDS;
    const uint64_t hash= duckdb::Hash<uint64_t>(
        (uint64_t) table->key_info[0].key_part[0].field->val_int());
    uint64_t places= duckdb::Hash<uint64_t>(hash);
    uint64_t *block= &bits[(hash & (blocks - 1)) * BLOCK_WORDS];
    bool found= true;
    for (uint i= 0; i < PROBES; i++, places>>= 9)
      found&= visitor(block[(places % 512) / 64],
                      uint64_t(1) << (places % 64));
    return found;
  }

  bool may_have(const TABLE *table)
  {
    return visit(table, [](uint64_t word, uint64_t bit) {
      return (word & bit) != 0;
    });
  }

  bool add(const TABLE *table)
  {
    if (bits.empty())
      return true;
    rows++;
    return visit(table, [](uint64_t &word, uint64_t bit) {
      const bool was_set= (word & bit) != 0;
      word|= bit;
      return was_set;
    });
  }
};

static int report_dml_exception(const char *what)
{
  my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_DML_ERROR, what, "DuckDB");
  return HA_DUCKDB_DML_ERROR;
}

int ha_duckdb::fill_key_filter(THD *thd)
{
  auto &filter= *m_key_filter;
  Field *key_field= table->key_info[0].key_part[0].field;
  const std::string column= quote_duckdb_identifier(std::string(
      key_field->field_name.str, key_field->field_name.length));

  const std::string new_row(reinterpret_cast<const char *>(table->record[0]),
                            table->s->reclength);
  MY_BITMAP *write_set= table->write_set;
  int error= 0;
  try
  {
    filter.capacity= std::max<ulonglong>(filter.rows, filter.table_rows) * 2;
    filter.capacity= std::max<ulonglong>(filter.capacity, 1000000);
    size_t words= KeyFilter::BLOCK_WORDS;
    while (words * 64 < filter.capacity * KeyFilter::BITS_PER_KEY)
      words*= 2;
    filter.bits.assign(words, 0);
    filter.rows= 0;

    DatabaseTableNames names(table->s->normalized_path.str);
    auto result= get_duckdb_context(thd)->get_connection().Submit(
        "SELECT " + column + " FROM " +
        quote_duckdb_identifier(names.db_name) + "." +
        quote_duckdb_identifier(names.table_name));
    if (result->HasError())
    {
      report_duckdb_error(thd, result->GetError(), HA_DUCKDB_DML_ERROR);
      error= HA_DUCKDB_DML_ERROR;
    }
    else
    {
      auto stream=
          std::make_unique<myduck::DuckdbChunkStream>(std::move(result));
      table->write_set= &table->s->all_set;
      while (!error && !stream->HasError())
      {
        auto chunk= stream->Fetch();
        if (!chunk || !chunk->size())
          break;
        if (thd_killed(thd))
          error= HA_ERR_ABORTED_BY_USER;
        for (size_t row= 0; !error && row < chunk->size(); row++)
        {
          duckdb::Value value= chunk->GetValue(0, row);
          store_duckdb_field_in_mysql_format(key_field, value, thd);
          filter.add(table);
        }
      }
      if (!error && stream->HasError())
      {
        report_duckdb_error(thd, stream->GetError(), HA_DUCKDB_DML_ERROR);
        error= HA_DUCKDB_DML_ERROR;
      }
    }
  }
  catch (const std::exception &e)
  {
    error= report_dml_exception(e.what());
  }
  table->write_set= write_set;
  memcpy(table->record[0], new_row.data(), new_row.size());
  if (error)
    filter.bits= std::vector<uint64_t>();
  return error;
}

void ha_duckdb::read_highest_keys(THD *thd)
{
  auto &filter= *m_key_filter;
  auto *ctx= get_duckdb_context(thd);
  if (ctx->get_batch_state() != myduck::BatchState::UNDEFINED)
    return;
  DatabaseTableNames names(table->s->normalized_path.str);
  auto &context= *ctx->get_connection().context;
  try
  {
    context.RunFunctionInTransaction([&]() {
      auto &entry= duckdb::Catalog::GetEntry<duckdb::TableCatalogEntry>(
          context, duckdb::QualifiedName(duckdb::Identifier::InvalidCatalog(),
                                         duckdb::Identifier(names.db_name),
                                         duckdb::Identifier(names.table_name)));
      auto &storage= entry.GetStorage();
      if (duckdb::DuckTransaction::Get(context, storage.GetAttached())
              .ChangesMade())
        return;
      Field *field= table->key_info[0].key_part[0].field;
      auto &column= entry.GetColumn(duckdb::Identifier(
          std::string(field->field_name.str, field->field_name.length)));
      auto statistics= storage.GetStatistics(
          context, duckdb::StorageIndex(column.StorageOid()));
      if (!statistics || !duckdb::NumericStats::HasMax(*statistics))
        return;
      const duckdb::Value max= duckdb::NumericStats::Max(*statistics);
      filter.highest= KeyFilter::ordinal(field, field->is_unsigned()
                                                    ? max.GetValue<uint64_t>()
                                                    : max.GetValue<int64_t>());
      filter.ordered= true;
    });
  }
  catch (const std::exception &)
  {
    filter.ordered= false;
  }
}

struct ha_duckdb::KeyProbe
{
  bool usable= false;
  Field *field= nullptr;
  duckdb::PhysicalType type;
  duckdb::shared_ptr<duckdb::DataTable> storage;
  duckdb::ArenaAllocator arena{duckdb::Allocator::DefaultAllocator()};
  duckdb::shared_ptr<duckdb::IndexEntry> primary;
  duckdb::LocalTableStorage *local= nullptr;
  duckdb::IndexEntry *local_primary= nullptr;
  uint64_t local_as_of= ~0ULL;

  static bool holds(duckdb::IndexEntry &entry, const duckdb::ARTKey &key)
  {
    auto handle= entry.GetReadHandle<duckdb::ART>();
    const duckdb::ART &art= *handle.operator->();
    if (duckdb::ARTOperator::Lookup(art, art.tree, key, 0))
      return true;
    auto added=
        handle.FindDelta(duckdb::IndexDeltaType::ADDED_DATA_DURING_CHECKPOINT);
    return added && duckdb::ARTOperator::Lookup(*added, added->tree, key, 0);
  }

  static bool any_holds(const duckdb::TableIndexList &indexes,
                        const duckdb::ARTKey &key)
  {
    for (const auto &index : indexes.IndexEntries())
      if (index->IsUnique() && holds(*index, key))
        return true;
    return false;
  }

  template <typename T> duckdb::ARTKey make(longlong value)
  {
    return duckdb::ARTKey::CreateARTKey<T>(arena, (T) value);
  }
};

int ha_duckdb::check_key_filter(THD *thd, bool *may_be_taken, bool *added)
{
  if (!m_key_filter)
  {
    m_key_filter= std::make_unique<KeyFilter>();
    m_key_filter->usable= !thd->in_sub_stmt;
    if (added && !thd->in_sub_stmt && !(m_key_probe && m_key_probe->usable))
      read_highest_keys(thd);
  }
  *may_be_taken= !(added && m_key_filter->above_highest(
                                table->key_info[0].key_part[0].field));
  if (!*may_be_taken || !m_key_filter->usable)
    return 0;
  auto &filter= *m_key_filter;
  if (filter.bits.empty())
  {
    if (filter.query_microseconds < 2000)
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
    if (filter.table_rows > KeyFilter::MAX_ROWS ||
        filter.query_microseconds <
            filter.table_rows * KeyFilter::FILL_MICROSECONDS)
      return 0;
  }
  else if (filter.rows < filter.capacity)
  {
    if (added)
    {
      *added= true;
      *may_be_taken= filter.add(table);
    }
    else
      *may_be_taken= filter.may_have(table);
    return 0;
  }
  else if (filter.rows > KeyFilter::MAX_ROWS)
  {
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

/* Fills another record than record[0], which holds the new row */
int ha_duckdb::store_duplicate(uchar *buf)
{
  auto &duplicate= *m_duplicate;
  THD *thd= ha_thd();
  const std::string new_row(reinterpret_cast<const char *>(table->record[0]),
                            table->s->reclength);
  std::vector<Field_blob *> blob_fields;
  for (uint i= 0; i < table->s->blob_fields; i++)
    blob_fields.push_back(
        static_cast<Field_blob *>(table->field[table->s->blob_field[i]]));
  duplicate.blobs.resize(blob_fields.size());
  for (size_t i= 0; i < blob_fields.size(); i++)
    blob_fields[i]->swap(duplicate.blobs[i], false);

  MY_BITMAP *write_set= table->write_set;
  table->write_set= &table->s->all_set;
  int error= 0;
  try
  {
    for (size_t i= 0; i < duplicate.fields.size(); i++)
    {
      duckdb::Value value= duplicate.row->GetValue(i, 0);
      store_duckdb_field_in_mysql_format(duplicate.fields[i], value, thd);
    }
  }
  catch (const std::exception &e)
  {
    error= report_dml_exception(e.what());
  }
  table->write_set= write_set;
  memcpy(buf, table->record[0], table->s->reclength);

  for (size_t i= 0; i < blob_fields.size(); i++)
    blob_fields[i]->swap(duplicate.blobs[i], false);
  memcpy(table->record[0], new_row.data(), new_row.size());
  return error;
}

static bool may_hold_other_locks(THD *thd)
{
#if MYSQL_VERSION_ID >= 110800
  const auto *log_engine= &binlog_tp;
#else
  const auto *log_engine= binlog_hton;
#endif
  if (thd->in_sub_stmt)
    return true;
  for (auto *list :
       {thd->transaction->all.ha_list, thd->transaction->stmt.ha_list})
    for (Ha_trx_info *info= list; info; info= info->next())
      if (info->ht() != duckdb_hton && info->ht() != log_engine)
        return true;
  return false;
}

static constexpr int ROW_IS_CLAIMED= -1000;
static constexpr int ROW_IS_REJECTED= -1001;

static bool reads_other_table(const THD *thd, const TABLE *table)
{
  for (const TABLE *open= thd->open_tables; open; open= open->next)
    if (open != table)
      return true;
  return false;
}

static bool is_column_that_cannot_be_null(Item *item)
{
  Item *real= item->real_item();
  return real->type() == Item::FIELD_ITEM &&
         (static_cast<Item_field *>(real)->field->flags & NOT_NULL_FLAG);
}

static bool may_be_rewritten(Item *item)
{
  if (item->type() == Item::COND_ITEM)
  {
    List_iterator_fast<Item> arguments(
        *static_cast<Item_cond *>(item)->argument_list());
    while (Item *argument= arguments++)
      if (may_be_rewritten(argument))
        return true;
    return false;
  }
  if (item->type() != Item::FUNC_ITEM)
    return false;
  auto *function= static_cast<Item_func *>(item);
  if ((function->functype() == Item_func::ISNULL_FUNC ||
       function->functype() == Item_func::ISNOTNULL_FUNC) &&
      is_column_that_cannot_be_null(function->arguments()[0]))
    return true;
  for (uint i= 0; i < function->argument_count(); i++)
    if (may_be_rewritten(function->arguments()[i]))
      return true;
  return false;
}

static bool can_test_rows(THD *thd, const TABLE *table)
{
  if (thd->lex->sql_command != SQLCOM_UPDATE &&
      thd->lex->sql_command != SQLCOM_DELETE)
    return false;
  Item *where= thd->lex->first_select_lex()->where;
  return !where || (!table->vfield && !(where->used_tables() & ~table->map) &&
                    !where->with_subquery() && !may_be_rewritten(where));
}

static int restart_after_row_owner(
    THD *thd, const myduck::RowOwnerRef &owner,
    const std::chrono::steady_clock::time_point &end)
{
  auto *ctx= get_duckdb_context(thd);
  std::string error;
  if (ctx->duckdb_trans_rollback(error))
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC, error.c_str(), "DuckDB");
    return HA_DUCKDB_DML_ERROR;
  }
  const char *old_info= thd_proc_info(thd, "Waiting for DuckDB row lock");
  bool ended= false;
  while (!(ended= myduck::wait_for_row_owner(owner,
                                             std::chrono::milliseconds(100))) &&
         !thd->killed && std::chrono::steady_clock::now() < end)
    ;
  thd_proc_info(thd, old_info);
  if (thd->killed)
    thd->send_kill_message();
  else if (!ended || std::chrono::steady_clock::now() >= end)
    my_error(ER_LOCK_WAIT_TIMEOUT, MYF(0));
  else if (ctx->duckdb_trans_begin(error))
    my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC, error.c_str(), "DuckDB");
  else
    return 0;
  return HA_DUCKDB_DML_ERROR;
}

static std::chrono::steady_clock::time_point row_lock_deadline(THD *thd)
{
  return std::chrono::steady_clock::now() +
         std::chrono::seconds(myduck::get_thd_lock_wait_timeout(thd));
}

bool ha_duckdb::may_wait_for_rows(THD *thd)
{
  auto *ctx= get_duckdb_context(thd);
  return ctx->began_in(thd->query_id) && !may_hold_other_locks(thd) &&
         ctx->statement_is_clean();
}

int ha_duckdb::read_key(THD *thd, const std::vector<Field *> &fields,
                        bool claim)
{
  const KEY &key= table->key_info[0];
  const bool row_id= !hides_row_id(table);
  ReadByKeyConvertor convertor(table, key, fields, row_id);
  auto &connection= get_duckdb_context(thd)->get_connection();
  const auto query= convertor.translate();
  auto result= myduck::duckdb_query(connection, query);
  if (result->HasError())
  {
    report_duckdb_error(thd, result->GetError(), HA_DUCKDB_DML_ERROR);
    return HA_DUCKDB_DML_ERROR;
  }
  auto row= result->Fetch();
  DatabaseTableNames names(table->s->normalized_path.str);
  if (!row || !row->size())
  {
    if (claim && may_wait_for_rows(thd) && !claim_key(thd, true))
      return ROW_IS_CLAIMED;
    return 0;
  }
  const bool only_skips= thd->lex->ignore && thd->lex->duplicates != DUP_UPDATE;
  if (claim && row_id && (!only_skips || may_wait_for_rows(thd)) &&
      !myduck::claim_stored_row(
          *connection.context, names.db_name, names.table_name,
          row->GetValue(fields.size(), 0).GetValue<int64_t>(), !only_skips))
    return ROW_IS_CLAIMED;
  if (row->size() > 1 || result->Fetch())
  {
    const std::string error=
        std::string(
            "more than one stored row has the same value for the UNIQUE key ") +
        key.name.str;
    my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_DML_ERROR, error.c_str(),
             "DuckDB");
    return HA_DUCKDB_DML_ERROR;
  }
  m_duplicate= std::make_unique<DuplicateRow>();
  m_duplicate->fields= fields;
  m_duplicate->row= std::move(row);
  return HA_ERR_FOUND_DUPP_KEY;
}

static std::vector<Field *> stored_fields(const TABLE *table)
{
  std::vector<Field *> fields;
  for (Field **field= table->field; *field; field++)
    if ((*field)->invisible < INVISIBLE_SYSTEM)
      fields.push_back(*field);
  return fields;
}

static bool changes_key(const TABLE *table, const uchar *old_row,
                        const uchar *new_row)
{
  return table->key_info[0].key_part[0].field->cmp_offset(old_row - new_row) !=
         0;
}

/*
  For INSERT IGNORE, REPLACE and INSERT ... ON DUPLICATE KEY UPDATE the server
  must hear about a taken key before DuckDB does: a violated constraint ends the
  DuckDB transaction.
*/
int ha_duckdb::find_duplicate(THD *thd)
{
  m_duplicate.reset();
  if (thd_killed(thd))
    return HA_ERR_ABORTED_BY_USER;
  try
  {
    return read_key(thd, stored_fields(table), true);
  }
  catch (const std::exception &e)
  {
    return report_dml_exception(e.what());
  }
}

bool ha_duckdb::new_primary_key(THD *thd)
{
  auto *ctx= get_duckdb_context(thd);
  auto &context= *ctx->get_connection().context;
  try
  {
    if (!m_key_probe)
    {
      m_key_probe= std::make_unique<KeyProbe>();
      Field *field= table->key_info[0].key_part[0].field;
      DatabaseTableNames names(table->s->normalized_path.str);
      context.RunFunctionInTransaction([&]() {
        auto &entry= duckdb::Catalog::GetEntry<duckdb::TableCatalogEntry>(
            context, duckdb::QualifiedName(duckdb::Identifier::InvalidCatalog(),
                                           duckdb::Identifier(names.db_name),
                                           duckdb::Identifier(names.table_name)));
        auto &column= entry.GetColumn(duckdb::Identifier(
            std::string(field->field_name.str, field->field_name.length)));
        m_key_probe->storage= entry.GetStorage().shared_from_this();
        m_key_probe->type= column.Type().InternalType();
        m_key_probe->storage->GetDataTableInfo()->BindIndexes(context);
        uint unique= 0;
        for (const auto &index :
             m_key_probe->storage->GetDataTableInfo()->GetIndexes().IndexEntries())
          if (index->IsUnique() && index->GetIndexType() == duckdb::ART::TYPE_NAME)
          {
            unique++;
            m_key_probe->primary= index;
          }
        m_key_probe->usable= unique == 1;
      });
      m_key_probe->field= field;
    }
    auto &probe= *m_key_probe;
    if (!probe.usable)
      return false;
    const longlong value= probe.field->val_int();
    const auto *buffered= ctx->find_appender(table);
    if (buffered && buffered->holds_key(value))
      return false;
    probe.arena.Reset();
    duckdb::ARTKey key;
    switch (probe.type)
    {
    case duckdb::PhysicalType::INT8: key= probe.make<int8_t>(value); break;
    case duckdb::PhysicalType::INT16: key= probe.make<int16_t>(value); break;
    case duckdb::PhysicalType::INT32: key= probe.make<int32_t>(value); break;
    case duckdb::PhysicalType::INT64: key= probe.make<int64_t>(value); break;
    case duckdb::PhysicalType::UINT8: key= probe.make<uint8_t>(value); break;
    case duckdb::PhysicalType::UINT16: key= probe.make<uint16_t>(value); break;
    case duckdb::PhysicalType::UINT32: key= probe.make<uint32_t>(value); break;
    case duckdb::PhysicalType::UINT64: key= probe.make<uint64_t>(value); break;
    default: return false;
    }
    if (probe.local_as_of != ctx->writes() || !probe.local)
    {
      auto &transaction= duckdb::DuckTransaction::Get(
          context, probe.storage->GetAttached());
      probe.local=
          duckdb::LocalStorage::Get(transaction).GetStorage(*probe.storage).get();
      probe.local_as_of= ctx->writes();
      probe.local_primary= nullptr;
      if (probe.local)
        for (const auto &index : probe.local->append_indexes.IndexEntries())
          if (index->IsUnique())
            probe.local_primary= index.get();
    }
    duckdb::LocalTableStorage *local= probe.local;
    if (KeyProbe::holds(*probe.primary, key) &&
        !(local && KeyProbe::any_holds(local->delete_indexes, key)))
      return false;
    if (probe.local_primary && KeyProbe::holds(*probe.local_primary, key))
      return false;
    return true;
  }
  catch (const std::exception &)
  {
    return false;
  }
}

bool ha_duckdb::claim_key(THD *thd, bool keep)
{
  if (m_key_claims_query != thd->query_id)
  {
    auto &context= *get_duckdb_context(thd)->get_connection().context;
    DatabaseTableNames names(table->s->normalized_path.str);
    m_key_claims_table=
        myduck::table_oid(context, names.db_name, names.table_name);
    m_key_claims= myduck::row_claims(context);
    m_key_claims_query= thd->query_id;
  }
  Field *field= table->key_info[table->s->primary_key].key_part[0].field;
  return myduck::claim_absent_key(*m_key_claims, m_key_claims_table,
                                  field->val_int(), keep);
}

int ha_duckdb::claim_new_key(THD *thd, bool keep)
{
  if (table->s->primary_key >= table->s->keys)
    return 0;
  try
  {
    if (!claim_key(thd, keep))
      return ROW_IS_CLAIMED;
  }
  catch (const std::exception &e)
  {
    return report_dml_exception(e.what());
  }
  return 0;
}

int ha_duckdb::find_duplicate_after_row_locks(THD *thd)
{
  auto *ctx= get_duckdb_context(thd);
  const bool can_restart= may_wait_for_rows(thd);
  const auto end= row_lock_deadline(thd);
  int ret= ROW_IS_CLAIMED;
  while (ret == ROW_IS_CLAIMED)
  {
    const auto blocker=
        myduck::take_row_blocker(*ctx->get_connection().context);
    if (!can_restart || !blocker || thd->killed)
    {
      report_duckdb_error(thd,
                          "TransactionContext Error: Conflict on update!",
                          HA_DUCKDB_DML_ERROR);
      return HA_DUCKDB_DML_ERROR;
    }
    if ((ret= restart_after_row_owner(thd, blocker, end)))
      return ret;
    if (m_key_filter)
      m_key_filter->ordered= false;
    myduck::BatchState batch_state;
    if ((ret= get_batch_state(thd, true, table, &batch_state, true)))
      return ret;
    ret= find_duplicate(thd);
  }
  return ret;
}

int ha_duckdb::write_row(const uchar *buf)
{
  DBUG_ENTER("ha_duckdb::write_row");
  int ret= 0;
  THD *thd= ha_thd();

  DBUG_ASSERT(table_share != nullptr && table != nullptr);
  MY_BITMAP *org_bitmap= dbug_tmp_use_all_columns(table, &table->read_set);

  if ((ret= refuse_time_key()))
  {
    dbug_tmp_restore_column_map(&table->read_set, org_bitmap);
    DBUG_RETURN(ret);
  }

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

  myduck::BatchState batch_state;
  bool may_be_taken= false, in_filter= false;
  if (m_reports_duplicates)
  {
    auto *ctx= get_duckdb_context(thd);
    const auto *buffered= ctx->find_appender(table);
    const bool misses_keys= buffered && !buffered->knows_all_keys();
    if (misses_keys)
      ret= get_batch_state(thd, true, table, &batch_state, true);
    if (!ret && (!buffered || misses_keys))
      ctx->record_keys(table);
  }
  if (!ret && m_reports_duplicates && !new_primary_key(thd))
    ret= check_key_filter(thd, &may_be_taken, &in_filter);
  if (!ret)
    ret= get_batch_state(thd, true, table, &batch_state,
                         may_be_taken || inserts_between_changes(thd, table));
  if (!ret && !may_be_taken && m_reports_duplicates)
  {
    const bool waits= may_wait_for_rows(thd);
    if (waits ||
        ((!thd->lex->ignore || thd->lex->duplicates == DUP_UPDATE) &&
         myduck::others_claim_keys(
             *get_duckdb_context(thd)->get_connection().context)))
      ret= claim_new_key(thd, waits);
  }
  if ((!ret && may_be_taken) || ret == ROW_IS_CLAIMED)
  {
    const ulonglong start= microsecond_interval_timer();
    if (!ret)
      ret= find_duplicate(thd);
    if (ret == ROW_IS_CLAIMED)
    {
      ret= find_duplicate_after_row_locks(thd);
      if (!ret || ret == HA_ERR_FOUND_DUPP_KEY)
      {
        const int found= ret;
        ret= get_batch_state(thd, true, table, &batch_state, true);
        if (!ret)
          ret= found;
      }
    }
    if (m_key_filter)
      m_key_filter->query_microseconds+= microsecond_interval_timer() - start;
  }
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
    else if (!myduck::CdcStage::Active() && !thd->is_error())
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
    note_given_id();
  if (ret == 0 && m_key_filter && !in_filter)
    m_key_filter->add(table);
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
                                    const Field *field, ulonglong from= 0)
{
  const std::string column= quote_duckdb_identifier(
      std::string(field->field_name.str, field->field_name.length));
  std::string query= "SELECT coalesce(max(" + column + "), 0)::HUGEINT FROM " +
                     quote_duckdb_identifier(db_name) + "." +
                     quote_duckdb_identifier(table_name);
  if (from)
    query+= " WHERE " + column + " >= " + std::to_string(from);
  return query;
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

static ulonglong ids_to_grid(ulonglong id, ulonglong offset,
                             ulonglong increment)
{
  const ulonglong next=
      increment == 1 ? id + 1
                     : (id + increment - offset) / increment * increment + offset;
  return (next > id ? next : ULONGLONG_MAX) - id;
}

/*
  Reserve ids for an AUTO_INCREMENT column from the DuckDB sequence backing it:
  at least @p need of them, consecutive, and up to @p want. At the end of the
  range of the column there can be fewer, as long as one of them is on the grid
  of @p offset and @p increment. They lie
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
                      ulonglong given, ulonglong reserved, ulonglong offset,
                      ulonglong increment, ulonglong need, ulonglong want)
{
  const std::string sequence= autoinc_sequence_of(thd, db_name, table_name);
  if (sequence.empty())
    return {0, 0};
  auto &con= get_duckdb_context(thd)->get_connection();
  const std::string literal= sequence_literal(db_name, sequence);

  ulonglong next= 0;
  if (sequence_position(con, db_name, sequence, next))
    return {0, 0};
  std::vector<ulonglong> ids;
  if (query_ids(con,
                highest_id_query(db_name, table_name, field,
                                 next ? next - 1 : 0),
                ids))
    return {0, 0};
  ulonglong used= std::max(given, ids[0]);
  if (reserved > (ulonglong) LONGLONG_MAX)
    used= std::max(used, reserved - 1);
  /*
    A sequence ends at the highest signed number, and asking for more would end
    the transaction. Above it only the table itself tells which ids are free.
  */
  if (used >= (ulonglong) LONGLONG_MAX)
  {
    if (!field->is_unsigned() || field->pack_length() < 8 ||
        ULONGLONG_MAX - used <= ids_to_grid(used, offset, increment))
      return {0, 0};
    return {used + 1, used + 1 + std::min(want, ULONGLONG_MAX - used - 1)};
  }
  const ulonglong last_id= highest_possible_id(field);
  const ulonglong taken= std::max(used, next ? next - 1 : 0);
  const ulonglong left= last_id > taken ? last_id - taken : 0;
  if (left < ids_to_grid(taken, offset, increment))
    return {0, 0};
  need= std::min(need, left);
  /* The rest of a block is lost when the table is closed */
  want= std::min({want, left, std::max({need, left / 100, autoinc_min_block})});

  if (next <= used &&
      query_ids(con,
                "SELECT setval(" + literal + ", " + std::to_string(used) +
                    ", true)",
                ids))
    return {0, 0};

  const std::string query=
      "SELECT min(x), max(x) FROM (SELECT nextval(" + literal +
      ") AS x FROM range(" + std::to_string(want) + ")) t";
  for (int attempt= 0; attempt < 4; attempt++)
  {
    if (query_ids(con, query, ids))
      return {0, 0};
    const ulonglong first= std::max(ids[0], used + 1),
                    last= std::min(ids[1], last_id);
    if (ids[1] - ids[0] + 1 == want && last >= first && last - first + 1 >= need)
    {
      if (con.HasActiveTransaction())
        get_duckdb_context(thd)->moved_sequences().insert(literal);
      return {first, last + 1};
    }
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
        id < range.end - 1 ? Autoinc_range{id + 1, range.end}
                           : Autoinc_range{0, 0};
    if (autoinc_range.compare_exchange_weak(range, rest))
      break;
  }
}

void Duckdb_share::forget_ids()
{
  highest_given_id.store(0);
  stored_checked.store(0);
  sequence_next.store(0);
  autoinc_range.store({0, 0});
}

void ha_duckdb::note_highest_id()
{
  const Field *field= table->found_next_number_field;
  if (!field || !bitmap_is_set(table->write_set, field->field_index))
    return;
  const DatabaseTableNames dt(table->s->normalized_path.str);
  const std::string sequence=
      autoinc_sequence_of(ha_thd(), dt.db_name, dt.table_name);
  auto &con= get_duckdb_context(ha_thd())->get_connection();
  mysql_mutex_lock(&share->autoinc_refill_mutex);
  const Duckdb_share::Autoinc_range cached= share->autoinc_range.load();
  ulonglong from= 0;
  if (cached.next < cached.end)
    from= cached.next;
  else if (!sequence.empty() &&
           !sequence_position(con, dt.db_name, sequence, from) && from)
    from--;
  std::vector<ulonglong> ids;
  if (!query_ids(con,
                 highest_id_query(dt.db_name, dt.table_name, field, from),
                 ids))
  {
    share->note_given_id(ids[0]);
  }
  mysql_mutex_unlock(&share->autoinc_refill_mutex);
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
  auto *context= get_duckdb_context(thd);
  const std::string literal= sequence_literal(dt.db_name, sequence);
  if (context->moved_sequences().count(literal))
    return;
  auto &con= context->get_connection();
  mysql_mutex_lock(&share->autoinc_refill_mutex);
  ulonglong next= 0;
  std::vector<ulonglong> ids;
  if (!sequence_position(con, dt.db_name, sequence, next))
  {
    const Field *field= table->found_next_number_field;
    const uint64_t files= myduck::loaded_files.load() + 1;
    const bool checked= share->stored_checked.load() == files;
    if (next <= id &&
        (checked ||
         !query_ids(con,
                    highest_id_query(dt.db_name, dt.table_name, field, id),
                    ids)))
    {
      /* Keep some for the next rows, as get_auto_increment() does */
      const ulonglong top= checked ? id : std::max(id, ids[0]);
      if (!checked)
      {
        share->note_given_id(top);
        if (!thd->in_active_multi_stmt_transaction())
          share->stored_checked.store(files);
      }
      const ulonglong last_id= highest_possible_id(field);
      const ulonglong more= std::min(
          autoinc_cache_size, last_id > top ? (last_id - top) / 100 : 0);
      if (con.HasActiveTransaction())
        context->moved_sequences().insert(literal);
      if (top < (ulonglong) LONGLONG_MAX &&
          !query_ids(con,
                     "SELECT setval(" + literal + ", " +
                         std::to_string(top + more) + ", true)",
                     ids))
      {
        next= top + more + 1;
        share->autoinc_range.store({top + 1, next});
      }
    }
    share->sequence_next.store(next);
    share->note_given_id(share->highest_given_id.load());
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
  if (share->loaded_files.load() != loaded)
  {
    THD *thd= ha_thd();
    const bool in_trx= thd->in_active_multi_stmt_transaction();
    if (!in_trx)
      share->loaded_files.store(loaded);
    if (!in_trx || get_duckdb_context(thd)
                       ->seen_loads()
                       .insert({share, loaded})
                       .second)
      share->autoinc_range.store({0, 0});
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

    share->autoinc_block=
        std::max(autoinc_cache_size,
                 cur.end && need > increment
                     ? std::min({share->autoinc_block * 2,
                                 std::min(need, autoinc_max_block) * 16,
                                 autoinc_max_block})
                     : 0ULL);
    ulonglong want= std::max(need, share->autoinc_block);
    DatabaseTableNames dt(table->s->normalized_path.str);
    const ulonglong given= share->highest_given_id.load();
    const Duckdb_share::Autoinc_range block= reserve_autoinc_block(
        ha_thd(), dt.db_name, dt.table_name, table->found_next_number_field,
        given, share->sequence_next.load(), offset, increment, need, want);
    const ulonglong first= block.next;
    if (first == 0)
    {
      cur= share->autoinc_range.load();
      if (cur.next < cur.end &&
          ids_to_grid(cur.next - 1, offset, increment) <= cur.end - cur.next)
      {
        nb_desired_values= std::max(
            1ULL,
            std::min(nb_desired_values, (cur.end - cur.next) / increment));
        need= std::min(nb_desired_values * increment, cur.end - cur.next);
        mysql_mutex_unlock(&share->autoinc_refill_mutex);
        continue;
      }
      mysql_mutex_unlock(&share->autoinc_refill_mutex);
      /* The only failure signal the server understands. */
      *first_value= ULONGLONG_MAX;
      *nb_reserved_values= 0;
      DBUG_VOID_RETURN;
    }
    /*
      Publish the new block minus our own share. Concurrent fast-path claims
      still come from the old range. Its remainder is joined to the new block if
      the two touch, and dropped otherwise: ids between them may already belong
      to a DuckDB-side writer. The unused ids become gaps, which AUTO_INCREMENT
      permits.
    */
    cur= share->autoinc_range.load();
    ulonglong start, taken, count;
    do
    {
      start= cur.next < cur.end && cur.end == first ? cur.next : first;
      count= std::max(
          1ULL, std::min(nb_desired_values, (block.end - start) / increment));
      taken= std::min(count * increment, block.end - start);
    } while (!share->autoinc_range.compare_exchange_weak(
        cur, {start + taken, block.end}));
    share->sequence_next.store(block.end);
    /* An id given meanwhile may lie in the new block. */
    const ulonglong given_now= share->highest_given_id.load();
    if (given_now != given)
      share->note_given_id(given_now);
    mysql_mutex_unlock(&share->autoinc_refill_mutex);

    *first_value= start;
    *nb_reserved_values= count;
    DBUG_VOID_RETURN;
  }
}

static bool is_key_of(const duckdb::UniqueConstraint &constraint,
                      const duckdb::ColumnList &columns, const KEY &key)
{
  const auto indexes= constraint.GetLogicalIndexes(columns);
  if (indexes.size() != key.user_defined_key_parts)
    return false;
  for (uint part= 0; part < key.user_defined_key_parts; part++)
  {
    const Field *field= key.key_part[part].field;
    const auto column= columns.GetColumn(duckdb::Identifier(std::string(
                                             field->field_name.str,
                                             field->field_name.length)))
                           .Logical();
    if (std::find(indexes.begin(), indexes.end(), column) == indexes.end())
      return false;
  }
  return true;
}

static bool has_primary_key_in_duckdb(THD *thd, const TABLE *table)
{
  const std::string schema(table->s->db.str, table->s->db.length);
  const std::string name(table->s->table_name.str, table->s->table_name.length);
  bool found= false;
  try
  {
    auto &context= *get_duckdb_context(thd)->get_connection().context;
    context.RunFunctionInTransaction([&]() {
      auto entry= duckdb::Catalog::GetEntry<duckdb::TableCatalogEntry>(
          context,
          duckdb::QualifiedName(duckdb::Identifier::InvalidCatalog(),
                                duckdb::Identifier(schema),
                                duckdb::Identifier(name)),
          duckdb::OnEntryNotFound::RETURN_NULL);
      if (!entry)
        return;
      for (const auto &constraint : entry->GetConstraints())
      {
        if (constraint->type != duckdb::ConstraintType::UNIQUE)
          continue;
        const auto &unique= constraint->Cast<duckdb::UniqueConstraint>();
        if (unique.IsPrimaryKey())
        {
          found= is_key_of(unique, entry->GetColumns(),
                           table->key_info[table->s->primary_key]);
          return;
        }
      }
      auto index= duckdb::Catalog::GetEntry<duckdb::IndexCatalogEntry>(
          context,
          duckdb::QualifiedName(duckdb::Identifier::InvalidCatalog(),
                                duckdb::Identifier(schema),
                                duckdb::Identifier("mdb_pk_" + name)),
          duckdb::OnEntryNotFound::RETURN_NULL);
      found= index && !index->comment.IsNull() &&
             index->comment.ToString() == pk_index_exprs(table);
    });
  }
  catch (std::exception &)
  {
    return false;
  }
  return found;
}

static bool exceeds_duckdb_decimal(const Field *field)
{
  return field->real_type() == MYSQL_TYPE_NEWDECIMAL &&
         static_cast<const Field_new_decimal *>(field)->precision > 38;
}

static bool looks_up_as_mariadb_compares(const KEY &key)
{
  for (uint part= 0; part < key.user_defined_key_parts; part++)
  {
    const Field *field= key.key_part[part].field;
    if (exceeds_duckdb_decimal(field))
      return false;
    const enum_field_types type= field->real_type();
    if (!field->has_charset() ||
        (type != MYSQL_TYPE_STRING && type != MYSQL_TYPE_VARCHAR))
      continue;
    const ulong state= field->charset()->state;
    if (!(state & MY_CS_BINSORT) ||
        (type == MYSQL_TYPE_VARCHAR && !(state & MY_CS_NOPAD)))
      return false;
  }
  return true;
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

  const int command= thd_sql_command(thd);
  if ((command == SQLCOM_REPLACE || command == SQLCOM_REPLACE_SELECT ||
       command == SQLCOM_LOAD) &&
      !compare_record(table))
    DBUG_RETURN(HA_ERR_RECORD_IS_THE_SAME);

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

  ret= duckdb_register_trx(thd);
  if (ret)
    DBUG_RETURN(ret);

  MY_BITMAP *org_bitmap= dbug_tmp_use_all_columns(table, &table->read_set);
  ret= refuse_time_key();
  dbug_tmp_restore_column_map(&table->read_set, org_bitmap);
  if (ret)
    DBUG_RETURN(ret);

  const bool found_row= std::exchange(m_changes_found_row, false);
  if (!found_row && (ret= claim_changed_row()))
    DBUG_RETURN(ret);
  if (m_key_filter)
    m_key_filter->ordered= false;
  bool may_be_taken= false;
  if (m_reports_duplicates && changes_key(table, old_row, new_row))
    ret= check_key_filter(thd, &may_be_taken, nullptr);
  myduck::BatchState batch_state;
  if (!ret)
    ret= get_batch_state(thd, false, table, &batch_state,
                         found_row || may_be_taken ||
                             finds_row_of_event(thd, table));
  if (!ret && may_be_taken)
  {
    const ulonglong start= microsecond_interval_timer();
    ret= find_duplicate(thd);
    if (m_key_filter)
      m_key_filter->query_microseconds+= microsecond_interval_timer() - start;
  }
  if (ret)
    DBUG_RETURN(ret);
  const longlong row_id= found_row ? -1 : ambiguous_row_id();

  if (batch_state == myduck::BatchState::NOT_IN_BATCH)
  {
    MY_BITMAP *write_set= table->write_set;
    if (update_modified_column_only &&
        calc_row_difference(old_row, new_row, table))
      table->write_set= &table->tmp_set;

    UpdateConvertor update_convertor(table, old_row, row_id);
    ret= execute_dml(thd, &update_convertor, found_row);
    table->write_set= write_set;
    bitmap_clear_all(&table->tmp_set);
    if (ret == 0)
      srv_duckdb_status.duckdb_rows_update++;
  }
  else
  {
    auto *ctx= get_duckdb_context(thd);
    ret= ctx->append_row_update(table, old_row);
    if (ret == 0)
      srv_duckdb_status.duckdb_rows_update_in_batch++;
    else if (!myduck::CdcStage::Active() && !thd->is_error())
    {
      UpdateConvertor update_convertor(table, old_row, row_id);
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
  if (ret == 0 && m_key_filter)
    m_key_filter->add(table);
  DBUG_RETURN(ret);
}

/**
  The row id, if rows of the table cannot be told apart by a primary key.
*/
longlong ha_duckdb::ambiguous_row_id()
{
  return names_rows_by_id(table) ? m_row_id : -1;
}

int ha_duckdb::delete_row(const uchar *buf)
{
  DBUG_ENTER("ha_duckdb::delete_row");
  int ret= 0;
  THD *thd= ha_thd();

  ret= duckdb_register_trx(thd);
  if (ret)
    DBUG_RETURN(ret);

  const bool found_row= std::exchange(m_changes_found_row, false);
  if (!found_row && (ret= claim_changed_row()))
    DBUG_RETURN(ret);
  myduck::BatchState batch_state;
  ret= get_batch_state(thd, false, table, &batch_state,
                       found_row || finds_row_of_event(thd, table));
  if (ret)
    DBUG_RETURN(ret);
  const longlong row_id=
      !found_row && buf == table->record[0] ? ambiguous_row_id() : -1;

  if (batch_state == myduck::BatchState::NOT_IN_BATCH)
  {
    DeleteConvertor convertor(table, buf, row_id);
    ret= execute_dml(thd, &convertor, found_row);
    if (ret == 0)
      srv_duckdb_status.duckdb_rows_delete++;
  }
  else
  {
    auto *ctx= get_duckdb_context(thd);
    ret= ctx->append_row_delete(table);
    if (ret == 0)
      srv_duckdb_status.duckdb_rows_delete_in_batch++;
    else if (!myduck::CdcStage::Active() && !thd->is_error())
    {
      DeleteConvertor convertor(table, buf, row_id);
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
  while (!(error= read_row(buf)))
    if (!key_cmp_if_same(table,
                         reinterpret_cast<const uchar *>(m_lookup_key.data()),
                         active_index, (uint) m_lookup_key.size()))
      break;
  return error;
}

int ha_duckdb::read_first_row_with_key(uchar *buf)
{
  int error;
  do
  {
    key_restore(table->record[0],
                reinterpret_cast<const uchar *>(m_lookup_key.data()),
                table->key_info + active_index, (uint) m_lookup_key.size());
    error= start_scan(m_lookup_parts);
    if (!error)
      error= next_row_with_key(buf);
    if (!error)
      error= claim_first_row(buf);
  } while (error == ROW_IS_CLAIMED);
  return error == ROW_IS_REJECTED ? 0 : error;
}

int ha_duckdb::index_read_map(uchar *buf, const uchar *key,
                              key_part_map keypart_map,
                              enum ha_rkey_function find_flag)
{
  DBUG_ENTER("ha_duckdb::index_read_map");
  if (find_flag == HA_READ_KEY_EXACT && buf == table->record[1] &&
      m_duplicate && active_index == table->s->primary_key)
  {
    if (int error= store_duplicate(buf))
      DBUG_RETURN(error);
    m_changes_found_row= true;
    DBUG_RETURN(0);
  }
  if (find_flag != HA_READ_KEY_EXACT || !key || buf != table->record[0] ||
      !can_read_again())
    DBUG_RETURN(HA_ERR_WRONG_COMMAND);

  if (active_index != table->s->primary_key || !enforces_primary_key() ||
      !looks_up_as_mariadb_compares(table->key_info[active_index]))
    DBUG_RETURN(HA_ERR_WRONG_COMMAND);

  const uint length= calculate_key_len(table, active_index, key, keypart_map);
  m_lookup_key.assign(reinterpret_cast<const char *>(key), length);
  m_lookup_parts= keypart_map;
  int error= read_first_row_with_key(buf);
  DBUG_RETURN(error == HA_ERR_END_OF_FILE ? HA_ERR_KEY_NOT_FOUND : error);
}

int ha_duckdb::index_next_same(uchar *buf, const uchar *, uint)
{
  DBUG_ENTER("ha_duckdb::index_next_same");
  if (!scan_state || buf != table->record[0])
    DBUG_RETURN(HA_ERR_WRONG_COMMAND);
  int error= next_row_with_key(buf);
  if (!error && (error= claim_first_row(buf)) == ROW_IS_CLAIMED)
    error= read_first_row_with_key(buf);
  DBUG_RETURN(error == ROW_IS_REJECTED ? 0 : error);
}

int ha_duckdb::index_end()
{
  DBUG_ENTER("ha_duckdb::index_end");
  if (scan_state)
  {
    m_last_lookup_row= current_row_id();
    keep_row_ids();
  }
  rnd_end();
  m_lookup_key.clear();
  DBUG_RETURN(0);
}

int ha_duckdb::index_next(uchar *)
{
  DBUG_ENTER("ha_duckdb::index_next");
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
  m_in_bulk_insert= false;
  m_highest_written_id= 0;
  m_reports_duplicates= m_changes_found_row= false;
  let_table_go();
  m_claims.reset();
  m_claims_first_row= false;
  m_claimed_query= 0;
  m_key_claims.reset();
  m_key_claims_query= 0;
  m_lock_deadline= {};
  m_duplicate.reset();
  m_key_filter.reset();
  m_key_probe.reset();
  m_row_source.reset();
  m_last_lookup_row= NO_ROW;
  m_row_id= -1;
  m_names_rows= -1;
  m_enforced_key= -1;
  DBUG_RETURN(0);
}

static duckdb::unique_ptr<duckdb::QueryResult>
query_rows(THD *thd, const std::string &query)
{
  auto result= get_duckdb_context(thd)->get_connection().Query(query);
  if (result->HasError())
    result->ThrowError();
  return result;
}

static std::string qualified_name(const TABLE *table)
{
  const DatabaseTableNames dt(table->s->normalized_path.str);
  return quote_duckdb_identifier(dt.db_name) + "." +
         quote_duckdb_identifier(dt.table_name);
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

static void append_row_ids(duckdb::DataChunk &chunk, std::vector<int64_t> &ids)
{
  duckdb::UnifiedVectorFormat format;
  chunk.data[0].ToUnifiedFormat(format);
  const auto *values= duckdb::UnifiedVectorFormat::GetData<int64_t>(format);
  for (size_t i= 0; i < chunk.size(); i++)
    ids.push_back(values[format.sel->get_index(i)]);
}

/** Let the scan read only the rows that the query finds */
void ha_duckdb::read_by_row_ids(NativeScan &scan, const std::string &query)
{
  auto ids= query_rows(ha_thd(), query);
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

/**
  Let DuckDB look for the row that an event changes in a table without a primary
  key. The server compares all its columns then.
*/
void ha_duckdb::find_row_of_event(NativeScan &scan)
{
  FindRowConvertor convertor(table);
  if (!convertor.compares_a_column() || !names_rows_by_id(table))
    return;
  std::string query= convertor.translate();
  if (convertor.compares_all_columns())
    query+= " LIMIT 1";
  read_by_row_ids(scan, query);
  if (!scan.row_ids.empty())
    return;
  scan.filtered= false;
  scan.rows_at_a_time= 0;
}

static bool writes_duckdb_table(const THD *thd)
{
  for (const TABLE *open= thd->open_tables; open; open= open->next)
    if (open->file->ht == duckdb_hton &&
        open->reginfo.lock_type >= TL_FIRST_WRITE)
      return true;
  return false;
}

static bool changes_duckdb_rows(THD *thd)
{
  switch (thd->lex->sql_command) {
  case SQLCOM_UPDATE:
  case SQLCOM_UPDATE_MULTI:
  case SQLCOM_DELETE:
  case SQLCOM_DELETE_MULTI:
    break;
  default:
    if (!myduck::thd_is_row_injection(thd))
      return false;
  }
  return writes_duckdb_table(thd);
}

static bool changes_read_rows(THD *thd, const TABLE *table)
{
  switch (thd->lex->sql_command) {
  case SQLCOM_UPDATE:
  case SQLCOM_UPDATE_MULTI:
  case SQLCOM_DELETE:
  case SQLCOM_DELETE_MULTI:
    return table->reginfo.lock_type >= TL_FIRST_WRITE &&
           !myduck::thd_is_row_injection(thd);
  default:
    return false;
  }
}

static bool reads_by_position(THD *thd, TABLE *table)
{
  if (thd->lex->sql_command == SQLCOM_ALTER_TABLE)
    return true;
  const JOIN_TAB *tab= table->reginfo.join_tab;
  if (!tab)
    return false;
  if (tab->keep_current_rowid)
    return true;
  const Filesort *sort= tab->filesort;
  if (!sort)
    return false;
  if (sort->sort_positions || !sort->sort_keys)
    return true;
  uint length, fields, nullable_fields, packable_length;
  if (!filesort_use_addons(
          table, sort->sort_keys->get_sort_length_with_memcmp_values(), &length,
          &fields, &nullable_fields, &packable_length))
    return true;
  return sort->limit != HA_POS_ERROR;
}

int ha_duckdb::start_scan(key_part_map lookup_parts)
{
  DBUG_ENTER("ha_duckdb::start_scan");
  rnd_end();
  m_last_lookup_row= NO_ROW;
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
  if (ret)
    DBUG_RETURN(ret);

  auto *ctx= get_duckdb_context(thd);
  std::string error_msg;
  if (ctx->flush_appenders(error_msg))
  {
    report_batch_error(current_thd, error_msg, HA_DUCKDB_APPEND_ERROR);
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
      if (changes_read_rows(thd, table))
      {
        m_claims= myduck::row_claims(context);
        m_claims_table= entry.oid;
        m_claims_first_row= m_claimed_query != thd->query_id &&
                            may_wait_for_rows(thd) &&
                            !reads_other_table(thd, table) &&
                            can_test_rows(thd, table);
      }
      else
      {
        m_claims.reset();
        m_claims_first_row= false;
      }
      auto scan= std::make_unique<NativeScan>();
      scan->storage= entry.GetStorage().shared_from_this();
      auto &transaction= duckdb::DuckTransaction::Get(
          context, scan->storage->GetAttached());
      /*
        A checkpoint can move rows and give them other row ids. As the DELETE
        of DuckDB does, stop that until the transaction ends.
      */
      const bool changes_rows= changes_duckdb_rows(thd);
      if (changes_rows)
        transaction.SetModifications(
            duckdb::DatabaseModificationType::DELETE_DATA);
      else if (reads_by_position(thd, table))
        scan->row_ids_lock=
            duckdb::DuckTransactionManager::Get(scan->storage->GetAttached())
                .SharedVacuumLock();
      scan->keeps_row_ids= changes_rows || scan->row_ids_lock;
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
      auto chunk= duckdb::make_uniq<duckdb::DataChunk>();
      chunk->Initialize(context, types);
      if (lookup_parts)
        add_key_filters(table, table->key_info[active_index], lookup_parts,
                        scan->fields, types, scan->filters);
      if (!m_row_source)
      {
        auto source= std::make_unique<RowSource>();
        source->storage= scan->storage;
        source->fields= scan->fields;
        source->columns.assign(columns.begin(), columns.end() - 1);
        source->row.Initialize(context,
                               {types.begin(), types.end() - 1});
        m_row_source= std::move(source);
      }
      open_native_scan(context, transaction, *scan, columns);
      current_chunk= std::move(chunk);
      scan_state= std::move(scan);
    });
    if (!lookup_parts && finds_row_of_event(thd, table))
      find_row_of_event(*scan_state);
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

static bool copies_table(const THD *thd)
{
  switch (thd->lex->sql_command)
  {
  case SQLCOM_ALTER_TABLE:
  case SQLCOM_CREATE_INDEX:
  case SQLCOM_DROP_INDEX:
  case SQLCOM_OPTIMIZE:
    return true;
  default:
    return false;
  }
}

static void report_lost_value(const Field *field)
{
  my_printf_error(ER_TRUNCATED_WRONG_VALUE_FOR_FIELD,
                  "DuckDB: a value of column '%s' cannot be converted",
                  MYF(0), field->field_name.str);
}

/**
  A stored value is no error, even if sql_mode refuses to write it now. A copy
  of the table stops at a value that strict mode does not let into the column.
*/
class KeepsStoredValues
{
public:
  KeepsStoredValues(THD *thd, bool copies)
      : m_thd(thd), m_mode(thd->variables.sql_mode),
        m_check(thd->count_cuted_fields), m_abort(thd->abort_on_warning)
  {
    thd->variables.sql_mode= (m_mode | MODE_INVALID_DATES) &
                             ~(MODE_NO_ZERO_DATE | MODE_NO_ZERO_IN_DATE |
                               MODE_STRICT_TRANS_TABLES |
                               MODE_STRICT_ALL_TABLES);
    if (copies)
      thd->variables.sql_mode|= MODE_STRICT_ALL_TABLES;
    thd->count_cuted_fields= copies ? CHECK_FIELD_WARN : CHECK_FIELD_IGNORE;
    thd->abort_on_warning= copies;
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

bool ha_duckdb::store_row(const duckdb::DataChunk &chunk, size_t row,
                          const std::vector<Field *> &fields, uchar *buf)
{
  /* The server compares the unused NULL bits too when it looks for a row */
  if (table->s->null_bytes && table->null_flags)
    memcpy(table->null_flags, table->s->default_values, table->s->null_bytes);
  /* store the fields of a tuple */
  THD *thd= ha_thd();
  const bool copies= copies_table(thd);
  const KeepsStoredValues keeps(thd, copies);
  const size_t count= fields.size();
  const Field *lost= nullptr;
  for (size_t col_idx= 0; col_idx < count; ++col_idx)
  {
    duckdb::Value value= chunk.data[col_idx].GetValue(row);
    Field *field= fields[col_idx];
    /* An empty ENUM that the table has stays one */
    const bool empty_enum= copies && field->real_type() == MYSQL_TYPE_ENUM &&
                           !value.IsNull() && value.ToString().empty();
    if (empty_enum)
      thd->count_cuted_fields= CHECK_FIELD_IGNORE;
    store_duckdb_field_in_mysql_format(field, value, thd);
    if (empty_enum)
      thd->count_cuted_fields= CHECK_FIELD_WARN;
    if (copies && !duckdb_time_is_in_range(field, value))
      lost= field;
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
  if (lost)
    report_lost_value(lost);
  return copies && thd->is_error();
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
                                           " WHERE rowid IN (" + ids + ")");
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

static bool stops_at_a_row_count(const THD *thd)
{
  const SELECT_LEX *select= thd->lex->first_select_lex();
  return select->limit_params.explicit_limit && !select->order_list.elements;
}

static bool equals_key_column(Item *item, const Field *column)
{
  if (item->type() != Item::FUNC_ITEM)
    return false;
  auto *func= static_cast<Item_func *>(item);
  if (func->functype() == Item_func::MULT_EQUAL_FUNC)
    return func->used_tables() && static_cast<Item_equal *>(func)->contains(
                                      const_cast<Field *>(column));
  if (func->functype() != Item_func::EQ_FUNC &&
      func->functype() != Item_func::IN_FUNC)
    return false;
  const uint sides= func->functype() == Item_func::EQ_FUNC ? 2 : 1;
  for (uint i= 0; i < sides; i++)
  {
    Item *side= func->arguments()[i]->real_item();
    if (side->type() == Item::FIELD_ITEM &&
        static_cast<Item_field *>(side)->field == column)
      return true;
  }
  return false;
}

static bool names_rows_by_key(const TABLE *table, Item *where)
{
  if (!where || table->s->primary_key >= table->s->keys)
    return false;
  const Field *column=
      table->field[table->key_info[table->s->primary_key].key_part[0].fieldnr -
                   1];
  if (where->type() == Item::COND_ITEM &&
      static_cast<Item_cond *>(where)->functype() == Item_func::COND_AND_FUNC)
  {
    List_iterator<Item> parts(
        *static_cast<Item_cond *>(where)->argument_list());
    while (Item *part= parts++)
      if (equals_key_column(part, column))
        return true;
    return false;
  }
  return equals_key_column(where, column);
}

int ha_duckdb::rnd_next(uchar *buf)
{
  DBUG_ENTER("ha_duckdb::rnd_next");
  int error;
  if (!m_claims_first_row || buf != table->record[0])
    DBUG_RETURN(read_row(buf));
  if (!stops_at_a_row_count(ha_thd()))
  {
    const bool by_key= names_rows_by_key(
        table, ha_thd()->lex->first_select_lex()->where);
    for (;;)
    {
      if (!by_key && myduck::claim_table(*m_claims, m_claims_table))
      {
        m_claimed_query= ha_thd()->query_id;
        m_claims_first_row= false;
        m_holds_table= true;
        DBUG_RETURN(read_row(buf));
      }
      if ((error= claim_statement_rows(buf)) != ROW_IS_CLAIMED ||
          (error= start_scan(0)) || !m_claims_first_row)
        break;
    }
    DBUG_RETURN(error ? error : read_row(buf));
  }
  while (!(error= read_row(buf)) && (error= claim_first_row(buf)))
  {
    if (error == ROW_IS_CLAIMED)
      error= start_scan(0);
    else if (error == ROW_IS_REJECTED)
      error= 0;
    if (error)
      break;
  }
  DBUG_RETURN(error);
}

class Warning_probe : public Internal_error_handler
{
public:
  bool warned= false;

  bool handle_condition(THD *, uint, const char *,
                        Sql_condition::enum_warning_level *level, const char *,
                        Sql_condition **) override
  {
    if (*level == Sql_condition::WARN_LEVEL_ERROR)
      return false;
    warned= true;
    return true;
  }
};

static bool matches_quietly(THD *thd, Item *where, bool &warned)
{
  Warning_probe probe;
  thd->push_internal_handler(&probe);
  const bool matches= where->val_bool();
  thd->pop_internal_handler();
  warned|= probe.warned;
  return matches;
}

int ha_duckdb::claim_statement_rows(uchar *buf)
{
  THD *thd= ha_thd();
  Item *where= thd->lex->first_select_lex()->where;
  std::vector<int64_t> ids;
  int error= 0;
  bool claimed= true, filtered= false, warned= false;
  if (where)
  {
    static const size_t BATCH= STANDARD_VECTOR_SIZE;
    size_t taken= 0;
    while (claimed && !(error= read_row(buf)))
    {
      const bool matches= matches_quietly(thd, where, warned);
      if (thd->is_error())
        break;
      if (!matches)
        continue;
      ids.push_back(m_row_id);
      if (ids.size() - taken == BATCH)
      {
        claimed= myduck::claim_read_rows(*m_claims, m_claims_table,
                                         ids.data() + taken, BATCH);
        taken= ids.size();
      }
    }
    filtered= !thd->is_error() && !warned;
    if (error == HA_ERR_END_OF_FILE)
      error= 0;
    if (!error && claimed)
      claimed= myduck::claim_read_rows(*m_claims, m_claims_table,
                                       ids.data() + taken, ids.size() - taken);
  }
  else
  {
    try
    {
      while (claimed && !thd->killed && fetch_chunk())
      {
        auto &row_ids= current_chunk->data[scan_state->fields.size()];
        row_ids.Flatten(current_chunk->size());
        claimed= myduck::claim_read_rows(
            *m_claims, m_claims_table,
            duckdb::FlatVector::GetData<int64_t>(row_ids),
            current_chunk->size());
      }
    }
    catch (std::exception &e)
    {
      rnd_end();
      report_duckdb_error(thd, duckdb::ErrorData(e).Message());
      return HA_ERR_INTERNAL_ERROR;
    }
  }
  if (error)
    return error;
  if (!claimed && (error= wait_for_claimed_row()))
    return error;
  m_claimed_query= thd->query_id;
  if ((error= start_scan(0)) || !filtered || !claimed)
    return error;
  scan_state->row_ids= std::move(ids);
  use_row_ids(*scan_state);
  return 0;
}

int ha_duckdb::wait_for_claimed_row()
{
  THD *thd= ha_thd();
  const auto blocker= myduck::take_row_blocker(
      *get_duckdb_context(thd)->get_connection().context);
  if (!blocker || !may_wait_for_rows(thd))
    return 0;
  rnd_end();
  m_row_source.reset();
  if (m_lock_deadline == std::chrono::steady_clock::time_point())
    m_lock_deadline= row_lock_deadline(thd);
  const int error= restart_after_row_owner(thd, blocker, m_lock_deadline);
  return error ? error : ROW_IS_CLAIMED;
}

int ha_duckdb::claim_first_row(uchar *buf)
{
  if (!m_claims_first_row || buf != table->record[0])
    return 0;
  THD *thd= ha_thd();
  Item *where= thd->lex->first_select_lex()->where;
  bool warned= false;
  if (where && !matches_quietly(thd, where, warned))
    return thd->is_error() || warned ? 0 : ROW_IS_REJECTED;
  if (myduck::claim_row(*m_claims, m_claims_table, m_row_id))
  {
    m_claims_first_row= false;
    m_claimed_query= thd->query_id;
    return 0;
  }
  return wait_for_claimed_row();
}

void ha_duckdb::let_table_go()
{
  if (m_holds_table)
    myduck::let_table_go(*m_claims);
  m_holds_table= false;
}

int ha_duckdb::claim_changed_row()
{
  if (m_holds_table && m_claims && m_row_id >= 0)
  {
    myduck::note_changed_row(*m_claims, m_row_id);
    return 0;
  }
  if (!m_claims || m_row_id < 0 ||
      myduck::claim_row(*m_claims, m_claims_table, m_row_id))
    return 0;
  myduck::take_row_blocker(
      *get_duckdb_context(ha_thd())->get_connection().context);
  report_duckdb_error(ha_thd(), "TransactionContext Error: Conflict on update!",
                      HA_DUCKDB_DML_ERROR);
  return HA_DUCKDB_DML_ERROR;
}

int ha_duckdb::read_row(uchar *buf)
{
  DBUG_ENTER("ha_duckdb::read_row");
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
    for (;; current_row_index++)
    {
      if (current_row_index >= current_chunk->size())
      {
        if (!fetch_chunk())
          DBUG_RETURN(HA_ERR_END_OF_FILE);
        current_chunk->data[scan_state->fields.size()].Flatten(
            current_chunk->size());
        m_chunk_row_ids= duckdb::FlatVector::GetData<int64_t>(
            current_chunk->data[scan_state->fields.size()]);
      }
      if (!scan_state->filtered || scan_state->rows_at_a_time ||
          std::binary_search(scan_state->row_ids.begin(),
                             scan_state->row_ids.end(),
                             m_chunk_row_ids[current_row_index]))
        break;
    }
    current_row_index++;

    memset(buf, 0, table->s->reclength);
    if (store_row(*current_chunk, current_row_index - 1, scan_state->fields,
                  buf))
    {
      rnd_end();
      DBUG_RETURN(HA_ERR_INTERNAL_ERROR);
    }
    m_row_id= m_chunk_row_ids[current_row_index - 1];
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

static bool updates_join_view(THD *thd, const TABLE *table)
{
  const TABLE_LIST *view= table->pos_in_table_list
                              ? table->pos_in_table_list->belong_to_view
                              : nullptr;
  if (!view)
    return false;
  uint count= 0;
  List_iterator_fast<TABLE_LIST> tables(
      thd->lex->first_select_lex()->leaf_tables);
  while (const TABLE_LIST *leaf= tables++)
    if (leaf->belong_to_view == view)
      count++;
  return count > 1;
}

static bool changes_joined_rows_wrongly(THD *thd, const TABLE *table)
{
  const enum_sql_command command= thd->lex->sql_command;
  if (command != SQLCOM_UPDATE && command != SQLCOM_UPDATE_MULTI &&
      command != SQLCOM_DELETE_MULTI)
    return false;
  if (command == SQLCOM_UPDATE && !updates_join_view(thd, table))
    return false;
  if (command != SQLCOM_DELETE_MULTI)
  {
    const SELECT_LEX *select= thd->lex->first_select_lex();
    if (select->order_list.elements || select->limit_params.explicit_limit)
      return true;
  }
  for (const TABLE *other= thd->open_tables; other; other= other->next)
    if (other != table && other->s == table->s &&
        other->reginfo.lock_type >= TL_FIRST_WRITE)
      return true;
  return false;
}

longlong ha_duckdb::current_row_id() const
{
  if (!scan_state || !current_row_index)
    return NO_ROW;
  return duckdb::FlatVector::GetData<int64_t>(
      current_chunk->data[scan_state->fields.size()])[current_row_index - 1];
}

void ha_duckdb::keep_row_ids()
{
  if (scan_state->row_ids_lock &&
      m_row_source->row_ids_lock != scan_state->row_ids_lock)
    m_row_source->row_ids_lock= scan_state->row_ids_lock;
}

void ha_duckdb::position(const uchar *)
{
  DBUG_ENTER("ha_duckdb::position");
  if (scan_state)
    keep_row_ids();
  int8store(ref, !scan_state                ? m_last_lookup_row
                 : scan_state->keeps_row_ids ? current_row_id()
                                             : NO_ROW);
  DBUG_VOID_RETURN;
}

int ha_duckdb::rnd_pos(uchar *buf, uchar *pos)
{
  DBUG_ENTER("ha_duckdb::rnd_pos");
  const longlong row_id= sint8korr(pos);
  if (!m_row_source || row_id == NO_ROW || !can_read_again() ||
      changes_joined_rows_wrongly(ha_thd(), table))
    DBUG_RETURN(HA_ERR_WRONG_COMMAND);
  auto &source= *m_row_source;
  try
  {
    auto &context= *get_duckdb_context(ha_thd())->get_connection().context;
    context.RunFunctionInTransaction([&]() {
      auto &transaction= duckdb::DuckTransaction::Get(
          context, source.storage->GetAttached());
      duckdb::ColumnFetchState state;
      duckdb::row_t id= row_id;
      duckdb::Vector row_ids(duckdb::LogicalType::ROW_TYPE,
                             duckdb::data_ptr_cast(&id), 1);
      source.row.Reset();
      auto table_lock=
          transaction.SharedLockTable(*source.storage->GetDataTableInfo());
      source.storage->Fetch(transaction, source.row, source.columns, row_ids,
                            1, state);
      if (source.row.size() != 1)
        return;
      memset(buf, 0, table->s->reclength);
      for (Field **field= table->field; *field; ++field)
        bitmap_set_bit(table->write_set, (*field)->field_index);
      store_row(source.row, 0, source.fields, buf);
    });
    if (source.row.size() != 1)
      DBUG_RETURN(HA_ERR_KEY_NOT_FOUND);
    m_last_lookup_row= row_id;
    m_row_id= row_id;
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
  if ((flag & HA_STATUS_ERRKEY) && m_duplicate)
    errkey= table->s->primary_key;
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

static bool commit_ddl(THD *thd);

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
    if (thd->lex->sql_command == SQLCOM_CREATE_TABLE && commit_ddl(thd))
      DBUG_RETURN(HA_ERR_GENERIC);
    break;
  case HA_EXTRA_ABORT_COPY:
    ctx->set_in_copy_ddl(false);
    break;
  case HA_EXTRA_IGNORE_DUP_KEY:
    m_reports_duplicates= reports_duplicates(thd, table);
    break;
  case HA_EXTRA_NO_IGNORE_DUP_KEY:
    m_reports_duplicates= false;
    m_key_filter.reset();
    m_key_probe.reset();
    break;
  default:
    break;
  }
  DBUG_RETURN(0);
}

static duckdb::unique_ptr<duckdb::QueryResult> run_after_row_locks(
    THD *thd,
    const std::function<duckdb::unique_ptr<duckdb::QueryResult>()> &run)
{
  auto *ctx= get_duckdb_context(thd);
  const bool can_restart=
      ctx->began_in(thd->query_id) && !may_hold_other_locks(thd);
  const auto end= row_lock_deadline(thd);
  for (;;)
  {
    auto result= run();
    if (!result->HasError() || !can_restart)
      return result;
    const auto blocker=
        myduck::take_row_blocker(*ctx->get_connection().context);
    if (!blocker || thd->killed)
      return result;
    if (restart_after_row_owner(thd, blocker, end))
      return nullptr;
  }
}

int ha_duckdb::delete_all_rows()
{
  DBUG_ENTER("ha_duckdb::delete_all_rows");
  int ret= 0;
  THD *thd= ha_thd();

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

  auto query_result= run_after_row_locks(thd, [&] {
    return myduck::duckdb_query(ctx->get_connection(), query);
  });
  if (!query_result)
    DBUG_RETURN(HA_DUCKDB_DML_ERROR);
  if (query_result->HasError())
  {
    report_duckdb_error(current_thd, query_result->GetError(),
                        HA_DUCKDB_DML_ERROR);
    DBUG_RETURN(HA_DUCKDB_DML_ERROR);
  }

  ctx->statement_wrote();
  DBUG_RETURN(0);
}

const COND *ha_duckdb::cond_push(const COND *)
{
  DBUG_ENTER("ha_duckdb::cond_push");
  DBUG_RETURN(NULL);
}

bool ha_duckdb::enforces_primary_key()
{
  if (m_enforced_key < 0)
    m_enforced_key= has_primary_key_in_duckdb(ha_thd(), table);
  return m_enforced_key;
}

bool ha_duckdb::can_name_rows()
{
  if (m_names_rows < 0)
    m_names_rows= table->s->primary_key == MAX_KEY
                      ? !has_inet_column(table) && names_rows_by_id(table)
                      : enforces_primary_key();
  return m_names_rows;
}

bool ha_duckdb::can_read_again()
{
  return table->reginfo.lock_type < TL_FIRST_WRITE || can_name_rows();
}

bool ha_duckdb::needs_single_rows()
{
  const SELECT_LEX *select= ha_thd()->lex->first_select_lex();
  return (select->order_list.elements ||
          select->limit_params.explicit_limit) &&
         can_name_rows();
}

int ha_duckdb::direct_delete_rows_init()
{
  DBUG_ENTER("ha_duckdb::direct_delete_rows_init");
  DBUG_RETURN(duckdb_dml_differs_from_mariadb(ha_thd()) || needs_single_rows()
                  ? HA_ERR_WRONG_COMMAND
                  : 0);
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
  if (ret)
    DBUG_RETURN(ret);

  auto *ctx= get_duckdb_context(thd);

  /* Flush any pending batch rows so DuckDB sees consistent data */
  std::string error_msg;
  if (ctx->flush_appenders(error_msg))
  {
    report_batch_error(current_thd, error_msg,
                       HA_DUCKDB_APPEND_ERROR);
    DBUG_RETURN(HA_DUCKDB_DML_ERROR);
  }

  /* Execute the original DELETE statement in DuckDB */
  LEX_STRING *qs= thd_query_string(thd);
  std::string query(qs->str, qs->length);
  auto result= run_after_row_locks(
      thd, [&] { return myduck::duckdb_query(thd, query, true); });
  if (!result)
    DBUG_RETURN(HA_DUCKDB_DML_ERROR);
  if (result->HasError())
  {
    report_duckdb_error(current_thd, result->GetError(),
                        HA_DUCKDB_DML_ERROR);
    DBUG_RETURN(HA_DUCKDB_DML_ERROR);
  }

  /* DuckDB returns a single row with the count of affected rows */
  try
  {
    auto chunk= result->Fetch();
    if (chunk && chunk->size() > 0)
    {
      auto val= chunk->GetValue(0, 0);
      *delete_rows= val.IsNull() ? 0 : val.GetValue<int64_t>();
    }
    else
      *delete_rows= 0;
  }
  catch (const std::exception &e)
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_DML_ERROR, e.what(), "DuckDB");
    DBUG_RETURN(HA_DUCKDB_DML_ERROR);
  }
  catch (...)
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_DML_ERROR, "unknown exception",
             "DuckDB");
    DBUG_RETURN(HA_DUCKDB_DML_ERROR);
  }

  ctx->statement_wrote();
  srv_duckdb_status.duckdb_rows_delete+= *delete_rows;

  DBUG_RETURN(0);
}

static bool assigns_address(List<Item> *update_fields)
{
  List_iterator_fast<Item> fields(*update_fields);
  while (Item *field= fields++)
    if (!strncasecmp(field->type_handler()->name().ptr(), "inet", 4))
      return true;
  return false;
}

int ha_duckdb::direct_update_rows_init(List<Item> *update_fields)
{
  DBUG_ENTER("ha_duckdb::direct_update_rows_init");
  List_iterator_fast<Item> fields(*update_fields);
  while (Item *item= fields++)
  {
    Field *field= static_cast<Item_field *>(item->real_item())->field;
    bool is_key;
    if (field->type() == MYSQL_TYPE_TIME &&
        (is_in_printed_key(ha_thd(), field, &is_key) || is_key))
      DBUG_RETURN(HA_ERR_WRONG_COMMAND);
  }
  DBUG_RETURN(duckdb_dml_differs_from_mariadb(ha_thd()) ||
                      assigns_address(update_fields) || needs_single_rows()
                  ? HA_ERR_WRONG_COMMAND
                  : 0);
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
  if (ret)
    DBUG_RETURN(ret);

  auto *ctx= get_duckdb_context(thd);

  /* Flush any pending batch rows so DuckDB sees consistent data */
  std::string error_msg;
  if (ctx->flush_appenders(error_msg))
  {
    report_batch_error(current_thd, error_msg,
                       HA_DUCKDB_APPEND_ERROR);
    DBUG_RETURN(HA_DUCKDB_DML_ERROR);
  }

  /* Execute the original UPDATE statement in DuckDB */
  LEX_STRING *qs= thd_query_string(thd);
  std::string query(qs->str, qs->length);
  auto result= run_after_row_locks(
      thd, [&] { return myduck::duckdb_query(thd, query, true); });
  if (!result)
    DBUG_RETURN(HA_DUCKDB_DML_ERROR);
  if (result->HasError())
  {
    report_duckdb_error(current_thd, result->GetError(),
                        HA_DUCKDB_DML_ERROR);
    DBUG_RETURN(HA_DUCKDB_DML_ERROR);
  }

  /* DuckDB returns a single row with the count of affected rows */
  ha_rows affected= 0;
  try
  {
    auto chunk= result->Fetch();
    if (chunk && chunk->size() > 0)
    {
      auto val= chunk->GetValue(0, 0);
      if (!val.IsNull())
        affected= val.GetValue<int64_t>();
    }
  }
  catch (const std::exception &e)
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_DML_ERROR, e.what(), "DuckDB");
    DBUG_RETURN(HA_DUCKDB_DML_ERROR);
  }
  catch (...)
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_DML_ERROR, "unknown exception",
             "DuckDB");
    DBUG_RETURN(HA_DUCKDB_DML_ERROR);
  }

  *update_rows= affected;
  *found_rows= affected;

  if (affected)
    note_highest_id();

  ctx->statement_wrote();
  srv_duckdb_status.duckdb_rows_update+= affected;

  DBUG_RETURN(0);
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
  /* Same rejection as external_lock(): DuckDB has no row locks. */
  if (thd_sql_command(thd) == SQLCOM_SELECT &&
      (lock_type == TL_READ_WITH_SHARED_LOCKS || lock_type >= TL_FIRST_WRITE))
  {
    my_error(ER_NOT_SUPPORTED_YET, MYF(0), "locking SELECT");
    DBUG_RETURN(HA_ERR_WRONG_COMMAND);
  }
  /* DuckDB does not support XA transactions. Reject DML early. */
  if (myduck::reject_xa_if_active(thd))
    DBUG_RETURN(HA_ERR_WRONG_COMMAND);
  DBUG_RETURN(duckdb_register_trx(thd));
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

    int ret= duckdb_register_trx(thd);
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

static bool duckdb_prints_time(Field *field)
{
  if (field->is_null())
    return true;
  const double value= field->val_real();
  return value >= 0 && value < 1000000;
}

static bool is_in_primary_key(const TABLE *table, const Field *field)
{
  if (myduck::ignore_pk || table->s->primary_key == MAX_KEY)
    return false;
  const KEY &key= table->key_info[table->s->primary_key];
  if (strcasecmp(key.name.str, "PRIMARY"))
    return false;
  for (uint i= 0; i < key.user_defined_key_parts; i++)
    if (key.key_part[i].fieldnr == field->field_index + 1)
      return true;
  return false;
}

bool ha_duckdb::is_in_printed_key(THD *thd, Field *field, bool *is_key)
{
  *is_key= is_in_primary_key(table, field);
  if (*is_key)
    return false;
  bool in_fk= false;
  if (table_in_foreign_key(thd, table, &in_fk))
    return true;
  if (!in_fk)
    return false;
  if (m_time_keys_query_id != thd->query_id)
  {
    const std::string db(table->s->db.str, table->s->db.length);
    const std::string name(table->s->table_name.str,
                           table->s->table_name.length);
    std::string columns;
    for (Field **each= table->field; *each; each++)
      columns+= std::string(columns.empty() ? "" : ",") +
                "count(*) FILTER (WHERE list_contains(list_transform("
                "constraint_column_names, lambda x: lower(x)), " +
                duckdb_lower_literal((*each)->field_name.str) + "))";
    m_time_keys.assign(table->s->fields, 0);
    if (duckdb_query_counts(
            thd,
            "SELECT " + columns +
                " FROM duckdb_constraints() WHERE database_name = "
                "current_database() AND constraint_type IN "
                "('PRIMARY KEY', 'FOREIGN KEY') AND lower(schema_name) = " +
                duckdb_lower_literal(db) +
                " AND lower(table_name) = " + duckdb_lower_literal(name),
            &m_time_keys))
      return true;
    m_time_keys_query_id= thd->query_id;
  }
  *is_key= m_time_keys[field->field_index] > 0;
  return false;
}

int ha_duckdb::refuse_time_key()
{
  for (Field **field= table->field; *field; field++)
  {
    if ((*field)->type() != MYSQL_TYPE_TIME || duckdb_prints_time(*field))
      continue;
    bool is_key;
    if (is_in_printed_key(ha_thd(), *field, &is_key))
      return HA_ERR_GENERIC;
    if (!is_key)
      continue;
    my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_DML_ERROR,
             "a TIME below 00:00:00 or over 99:59:59 cannot be stored in a "
             "PRIMARY KEY or FOREIGN KEY column",
             "DuckDB");
    if (thd_sql_command(ha_thd()) == SQLCOM_ALTER_TABLE)
    {
      std::string error;
      get_duckdb_context(ha_thd())->duckdb_trans_rollback(error);
    }
    return HA_DUCKDB_DML_ERROR;
  }
  return 0;
}

/* See the forward declaration above get_batch_state(). */
static bool table_in_foreign_key(THD *thd, TABLE *table, bool *in_fk)
{
  auto *ctx= get_duckdb_context(thd);
  const DatabaseTableNames dt(table->s->normalized_path.str);
  std::string key= dt.db_name + "." + dt.table_name;
  for (auto &c : key)
    c= my_tolower(system_charset_info, c);

  auto &cache= ctx->fk_tables();
  auto it= cache.find(key);
  if (it != cache.end())
  {
    *in_fk= it->second;
    return false;
  }

  std::vector<int64_t> counts(1);
  if (duckdb_query_counts(thd, duckdb_foreign_key_count_query(dt.db_name,
                                                         dt.table_name),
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
                      "PRIMARY KEY uses a case- or accent-insensitive "
                      "collation",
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
  const char *kind= found.view ? "view" : "table";
  if (!found.exact && myduck::table_in_server(found.db, found.table))
    my_printf_error(ER_TABLE_EXISTS_ERROR,
                    "DuckDB does not tell '%s.%s' from its %s '%s.%s': it "
                    "compares names without case",
                    MYF(0), db.c_str(), table.c_str(), kind, found.db.c_str(),
                    found.table.c_str());
  else
    my_printf_error(ER_TABLE_EXISTS_ERROR,
                    "DuckDB still has a %s '%s.%s' that MariaDB does not "
                    "know. DROP TABLE removes it; if MariaDB has another table "
                    "of this name, rename that one first",
                    MYF(0), kind, found.exact ? db.c_str() : found.db.c_str(),
                    found.exact ? table.c_str() : found.table.c_str());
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

static bool commit_ddl(THD *thd)
{
  std::string error_msg;
  auto *ctx= get_duckdb_context(thd);
  if (!ctx->flush_appenders(error_msg) && !ctx->duckdb_trans_commit(error_msg))
    return false;
  push_duckdb_query_error(error_msg);
  ctx->duckdb_trans_rollback(error_msg);
  return true;
}

/**
  DT has to run an ALTER with LOCK=NONE that the DT source could run. The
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

static bool creates_with_rows(THD *thd)
{
  return thd->lex->sql_command == SQLCOM_CREATE_TABLE &&
         thd->lex->first_select_lex()->item_list.elements;
}

int ha_duckdb::create(const char *name, TABLE *form,
                      HA_CREATE_INFO *create_info)
{
  DBUG_ENTER("ha_duckdb::create");
  THD *thd= ha_thd();
  replace_lock_none(thd, create_info);

  DatabaseTableNames dt(name);
  if (thd->lex->sql_command == SQLCOM_CREATE_TABLE &&
      !get_duckdb_context(thd)->has_transaction() &&
      lock_parents(thd, create_info, dt.db_name, dt.table_name))
    DBUG_RETURN(HA_DUCKDB_CREATE_ERROR);

  int ret= duckdb_register_trx(thd);
  if (ret)
    DBUG_RETURN(ret);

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
    if (!(thd->variables.option_bits & OPTION_NOT_AUTOCOMMIT) ||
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

  if (!creates_with_rows(thd) && commit_ddl(thd))
    DBUG_RETURN(HA_DUCKDB_CREATE_ERROR);

  DBUG_RETURN(0);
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
  failing drop in a multi-table DROP TABLE rolls the statement back in
  DuckDB only. A parent listed before its child would therefore leave an
  orphan table in DuckDB. So the whole list is checked before the first
  DuckDB table is dropped, and every DuckDB table of such a statement is
  refused alike. The verdict is the same on every call of the statement, so
  it is computed once (per query_id) and reported on each call.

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

static bool server_has_files(const DatabaseTableNames &dt)
{
  char path[FN_REFLEN + 1];
  build_table_filename(path, sizeof(path) - 1, dt.db_name.c_str(),
                       dt.table_name.c_str(), reg_ext, 0);
  return !access(path, F_OK);
}

static int duckdb_discover_table_existence(handlerton *, const char *db,
                                           const char *table_name)
{
  char path[FN_REFLEN + 1];
  build_table_filename(path, sizeof(path) - 1, db, table_name, reg_ext, 0);
  if (!access(path, F_OK))
    return 1;
  THD *thd= current_thd;
  if (!thd || thd->lex->sql_command != SQLCOM_CREATE_TABLE ||
      thd->lex->tmp_table() ||
      !strncmp(table_name, "#sql", 4))
    return 0;
  const auto &create= thd->lex->create_info;
  if (!create.like() &&
      (create.used_fields & HA_CREATE_USED_ENGINE
           ? create.db_type
           : ha_default_handlerton(thd)) != duckdb_hton)
    return 0;
  try
  {
    const auto found= myduck::find_in_catalog(
        get_duckdb_context(thd)->get_connection(), db, table_name);
    if (!found.taken || !found.exact)
      return 0;
    report_name_taken(db, table_name, found);
    return 1;
  }
  catch (const std::exception &)
  {
    return 0;
  }
}

static std::string definition_version(const LEX_CUSTRING &version)
{
  return myduck::hex(std::string(
      reinterpret_cast<const char *>(version.str), version.length));
}

static int duckdb_check_version(handlerton *, const char *path,
                                const LEX_CUSTRING *version, ulonglong)
{
  DatabaseTableNames dt(path);
  try
  {
    auto con= myduck::DuckdbManager::CreateConnection();
    if (!con)
      return 1;
    auto result= myduck::duckdb_query(
        *con, "SELECT count(*) FROM duckdb_tables() WHERE "
              "database_name = current_database() AND lower(schema_name) = "
              "lower(" + duckdb_name_literal(dt.db_name) +
              ") AND lower(table_name) = lower(" +
              duckdb_name_literal(dt.table_name) + ") AND comment = '" +
              definition_version(*version) + "'");
    if (result->HasError())
      return 1;
    auto chunk= result->Fetch();
    return !chunk || !chunk->GetValue(0, 0).GetValue<int64_t>();
  }
  catch (const std::exception &)
  {
    return 1;
  }
}

int ha_duckdb::delete_table(const char *name)
{
  DBUG_ENTER("ha_duckdb::delete_table");
  THD *thd= ha_thd();

  if (auto *context= get_duckdb_context(thd); !context->has_transaction())
  {
    const DatabaseTableNames child(name);
    try
    {
      if (lock_own_parents(thd, context->get_connection(), child.db_name,
                           child.table_name, MDL_SHARED_NO_WRITE))
        DBUG_RETURN(HA_DUCKDB_DROP_TABLE_ERROR);
    }
    catch (const std::exception &e)
    {
      push_duckdb_query_error(duckdb::ErrorData(e).Message());
      DBUG_RETURN(HA_DUCKDB_DROP_TABLE_ERROR);
    }
  }

  int ret= duckdb_register_trx(thd);
  if (ret)
    DBUG_RETURN(ret);

  if (get_duckdb_context(thd)->duckdb_trans_invalidated())
  {
    std::string rollback_msg;
    if (get_duckdb_context(thd)->duckdb_trans_rollback(rollback_msg) ||
        (ret= duckdb_register_trx(thd)))
      DBUG_RETURN(HA_DUCKDB_DROP_TABLE_ERROR);
  }

  DatabaseTableNames dt(name);
  myduck::CdcStage::RetainBreak(dt.db_name, dt.table_name);
  /* The FK lookups of the transaction, see table_in_foreign_key() */
  get_duckdb_context(thd)->fk_tables().clear();

  bool view= false;
  try
  {
    const bool unknown=
        !duckdb::StringUtil::StartsWith(dt.table_name, "#sql") &&
        !server_has_files(dt);
    if (unknown &&
        !myduck::lock_twin_names(thd, dt.db_name, dt.table_name))
      DBUG_RETURN(HA_ERR_NO_SUCH_TABLE);
    const auto found= myduck::find_in_catalog(
        get_duckdb_context(thd)->get_connection(), dt.db_name, dt.table_name);
    if ((found.taken ? !found.exact : unknown) ||
        (unknown && thd->lex->sql_command == SQLCOM_DROP_SEQUENCE))
      DBUG_RETURN(HA_ERR_NO_SUCH_TABLE);
    view= found.view;
  }
  catch (const std::exception &e)
  {
    push_duckdb_query_error(duckdb::ErrorData(e).Message());
    DBUG_RETURN(HA_DUCKDB_DROP_TABLE_ERROR);
  }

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
      if (deferred_drops.thd != thd || deferred_drops.query_id != thd->query_id)
        deferred_drops= {thd, thd->query_id, {}};
      deferred_drops.tables.emplace_back(dt.db_name, dt.table_name);
      DBUG_RETURN(0);
    }
  }

  std::string query= std::string(view ? "DROP VIEW IF EXISTS "
                                      : "DROP TABLE IF EXISTS ") +
                     quote_duckdb_identifier(dt.db_name) + "." +
                     quote_duckdb_identifier(dt.table_name);

  auto *ctx= get_duckdb_context(thd);
  std::string sequence, seq_error;
  if (!view && find_table_sequence(ctx->get_connection(), dt.db_name,
                                   dt.table_name, sequence, seq_error))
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
      if (deferred_drops.thd != thd || deferred_drops.query_id != thd->query_id)
        deferred_drops= {thd, thd->query_id, {}};
      deferred_drops.tables.emplace_back(dt.db_name, dt.table_name);
      DBUG_RETURN(0);
    }
    push_duckdb_query_error(query_result->GetError());
    DBUG_RETURN(HA_DUCKDB_DROP_TABLE_ERROR);
  }

  if (view)
    push_warning_printf(thd, Sql_condition::WARN_LEVEL_NOTE, ER_UNKNOWN_ERROR,
                        "DuckDB: dropped the view '%s.%s', which MariaDB did "
                        "not know",
                        dt.db_name.c_str(), dt.table_name.c_str());

  /* The AUTO_INCREMENT sequence goes after the table, see the helper. */
  if (drop_table_sequence(ctx->get_connection(), dt.db_name, dt.table_name,
                          sequence, seq_error))
  {
    push_duckdb_query_error(seq_error);
    DBUG_RETURN(HA_DUCKDB_DROP_TABLE_ERROR);
  }

  if (commit_ddl(thd))
    DBUG_RETURN(HA_DUCKDB_DROP_TABLE_ERROR);

  DBUG_RETURN(0);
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

int ha_duckdb::rename_table(const char *from, const char *to)
{
  DBUG_ENTER("ha_duckdb::rename_table");
  THD *thd= ha_thd();

  int ret= duckdb_register_trx(thd);
  if (ret)
    DBUG_RETURN(ret);

  if (get_duckdb_context(thd)->duckdb_trans_invalidated())
  {
    std::string rollback_msg;
    if (get_duckdb_context(thd)->duckdb_trans_rollback(rollback_msg) ||
        (ret= duckdb_register_trx(thd)))
      DBUG_RETURN(HA_DUCKDB_RENAME_ERROR);
  }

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
    std::string rollback_msg;
    if (get_duckdb_context(thd)->duckdb_trans_rollback(rollback_msg))
      sql_print_warning("DuckDB: rollback of a failed rename failed: %s",
                        rollback_msg.c_str());
    return HA_DUCKDB_RENAME_ERROR;
  };

  DatabaseTableNames old_t(from);
  DatabaseTableNames new_t(to);
  myduck::CdcStage::RetainBreak(old_t.db_name, old_t.table_name);
  myduck::CdcStage::RetainBreak(new_t.db_name, new_t.table_name);
  get_duckdb_context(thd)->fk_tables().clear();

  auto &con= get_duckdb_context(thd)->get_connection();
  bool replaces= false;
  try
  {
    if (duckdb::StringUtil::StartsWith(new_t.table_name, "#sql-backup") &&
        myduck::has_foreign_keys(con, old_t.db_name, old_t.table_name))
      DBUG_RETURN(0);
    replaces= myduck::has_noted_foreign_keys(con, old_t.db_name,
                                             old_t.table_name);
  }
  catch (const std::exception &e)
  {
    push_duckdb_query_error(duckdb::ErrorData(e).Message());
    DBUG_RETURN(fail());
  }

  if (thd->lex->sql_command == SQLCOM_END ||
      duckdb::StringUtil::StartsWith(old_t.table_name, "#sql-backup"))
  {
    auto names= [](const DatabaseTableNames &t) {
      return "count(*) FILTER (lower(schema_name)=lower(" +
             duckdb_name_literal(t.db_name) + ") AND table_name=" +
             duckdb_name_literal(t.table_name) + ")";
    };
    auto found= myduck::duckdb_query(
        get_duckdb_context(thd)->get_connection(),
        "SELECT " + names(old_t) + ", " + names(new_t) +
            " FROM duckdb_tables()");
    if (!found->HasError())
    {
      auto row= found->Fetch();
      if (row && !row->GetValue(0, 0).GetValue<int64_t>() &&
          row->GetValue(1, 0).GetValue<int64_t>())
        DBUG_RETURN(0);
    }
  }

  if (replaces)
  {
    auto *ctx= get_duckdb_context(thd);
    std::string error_msg;
    if (ctx->flush_appenders(error_msg))
    {
      push_duckdb_query_error(error_msg);
      DBUG_RETURN(fail());
    }
    if (ctx->duckdb_trans_rollback(error_msg) ||
        lock_changed_tables(thd, old_t.db_name, new_t.table_name) ||
        ctx->duckdb_trans_begin(error_msg))
    {
      if (!error_msg.empty())
        push_duckdb_query_error(error_msg);
      DBUG_RETURN(fail());
    }
    if (replace_table(con, old_t.db_name, new_t.table_name, old_t.table_name))
      DBUG_RETURN(fail());
    if (ctx->duckdb_trans_commit(error_msg))
    {
      push_duckdb_query_error(error_msg);
      DBUG_RETURN(fail());
    }
    DBUG_RETURN(0);
  }

  auto convertor= std::make_unique<RenameTableConvertor>(
      old_t.db_name, old_t.table_name, new_t.db_name, new_t.table_name);

  if (convertor->check())
    DBUG_RETURN(fail());

  if (!duckdb::StringUtil::CIEquals(old_t.table_name, new_t.table_name))
  {
    try
    {
      const auto found= myduck::find_in_catalog(
          get_duckdb_context(thd)->get_connection(), new_t.db_name,
          new_t.table_name);
      if (found.taken)
      {
        report_name_taken(new_t.db_name, new_t.table_name, found);
        DBUG_RETURN(fail());
      }
    }
    catch (const std::exception &e)
    {
      push_duckdb_query_error(duckdb::ErrorData(e).Message());
      DBUG_RETURN(fail());
    }
  }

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
      DBUG_RETURN(fail());
    if (as_child > 0 || as_parent > 0)
    {
      my_printf_error(ER_ALTER_OPERATION_NOT_SUPPORTED,
                      "DuckDB: cannot rename '%s': it %s a FOREIGN KEY",
                      MYF(0), old_t.table_name.c_str(),
                      as_child > 0 ? "is the child of" : "is referenced by");
      DBUG_RETURN(fail());
    }
  }

  std::string query= convertor->translate();

  auto *ctx= get_duckdb_context(thd);
  std::string error_msg;
  if (ctx->flush_appenders(error_msg))
  {
    push_duckdb_query_error(error_msg);
    DBUG_RETURN(fail());
  }

  std::string pk_exprs;
  if (get_pk_index_exprs(ctx->get_connection(), old_t.db_name,
                         old_t.table_name, pk_exprs))
    DBUG_RETURN(fail());
  if (!pk_exprs.empty())
    query= pk_index_drop_stmt(old_t.db_name, old_t.table_name) + query +
           pk_index_create_stmt(new_t.db_name, new_t.table_name, pk_exprs);

  auto query_result= myduck::duckdb_query(ctx->get_connection(), query);

  if (query_result->HasError())
  {
    push_duckdb_query_error(query_result->GetError());
    DBUG_RETURN(fail());
  }
  if (ctx->duckdb_trans_commit(error_msg))
  {
    push_duckdb_query_error(error_msg);
    DBUG_RETURN(fail());
  }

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
    my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_TRUNCATE_TABLE_ERROR, query_result->GetError().c_str(), "DuckDB");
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

  DBUG_RETURN(0);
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
  if (from->real_type() == MYSQL_TYPE_ENUM ||
      from->real_type() == MYSQL_TYPE_SET)
  {
    StringBuffer<MAX_FIELD_WIDTH> old_members, new_members;
    from->sql_type(old_members);
    to->sql_type(new_members);
    std::string warning;
    return from->real_type() == to->real_type() &&
           old_members.length() == new_members.length() &&
           !memcmp(old_members.ptr(), new_members.ptr(),
                   old_members.length()) &&
           myduck::get_duckdb_collation(from->charset(), warning) ==
               myduck::get_duckdb_collation(to->charset(), warning);
  }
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

/** Whether DuckDB refuses the ALTER for a table that has FOREIGN KEYs */
static bool changes_columns(duckdb::Connection &con, const TABLE *table,
                            const Alter_inplace_info *ha_alter_info)
{
  const std::string db(table->s->db.str, table->s->db.length),
      name(table->s->table_name.str, table->s->table_name.length);
  const bool referenced= !myduck::dependent_tables(con, db, name).empty();
  std::set<std::string> keys;
  for (const auto &column : myduck::foreign_key_columns(con, db, name, true))
    keys.insert(duckdb::StringUtil::Lower(column));
  if (ha_alter_info->handler_flags & ALTER_DROP_COLUMN)
  {
    if (referenced)
      return true;
    int last_key_field= -1;
    for (Field **field= table->field; *field; field++)
      if (keys.count(duckdb::StringUtil::Lower((*field)->field_name.str)))
        last_key_field= (*field)->field_index;
    for (Field **field= table->field; *field; field++)
      if (((*field)->flags & FIELD_IS_DROPPED) &&
          (*field)->field_index <= last_key_field)
        return true;
  }
  List_iterator<Create_field> it(ha_alter_info->alter_info->create_list);
  while (const Create_field *column= it++)
  {
    const Field *old= column->field;
    if (!old)
    {
      if (referenced && column->flags & NOT_NULL_FLAG)
        return true;
      continue;
    }
    if (!referenced &&
        !keys.count(duckdb::StringUtil::Lower(old->field_name.str)))
      continue;
    if (!old->is_equal(*column) ||
        system_charset_info->strnncoll(
            old->field_name.str, old->field_name.length,
            column->field_name.str, column->field_name.length) ||
        (referenced && (old->flags ^ column->flags) & NOT_NULL_FLAG))
      return true;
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

  /* The server checks a new constraint only for rows that it copies */
  if ((ha_alter_info->alter_info->flags | ha_alter_info->handler_flags) &
      ALTER_ADD_CHECK_CONSTRAINT)
    DBUG_RETURN(HA_ALTER_INPLACE_NOT_SUPPORTED);

  if (changes_values(ha_thd(), table, altered_table, ha_alter_info))
    DBUG_RETURN(HA_ALTER_INPLACE_NOT_SUPPORTED);

  bool has_keys= false;
  if (table_in_foreign_key(ha_thd(), table, &has_keys))
    DBUG_RETURN(HA_ALTER_ERROR);
  if (has_keys)
  {
    try
    {
      if (changes_columns(get_duckdb_context(ha_thd())->get_connection(),
                          table, ha_alter_info))
        DBUG_RETURN(HA_ALTER_INPLACE_NOT_SUPPORTED);
    }
    catch (const std::exception &e)
    {
      push_duckdb_query_error(duckdb::ErrorData(e).Message());
      DBUG_RETURN(HA_ALTER_ERROR);
    }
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

    std::string new_name(thd->lex->name.str, thd->lex->name.length);
    if (lower_case_table_names)
      new_name= duckdb::StringUtil::Lower(new_name);
    if (!duckdb::StringUtil::CIEquals(name, new_name))
    {
      if (table->found_next_number_field)
        DBUG_RETURN(HA_ALTER_INPLACE_NOT_SUPPORTED);
      try
      {
        const auto found= myduck::find_in_catalog(
            get_duckdb_context(thd)->get_connection(), db, new_name);
        if (found.taken)
        {
          report_name_taken(db, new_name, found);
          DBUG_RETURN(HA_ALTER_ERROR);
        }
      }
      catch (const std::exception &e)
      {
        push_duckdb_query_error(duckdb::ErrorData(e).Message());
        DBUG_RETURN(HA_ALTER_ERROR);
      }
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
  int ret= duckdb_register_trx(thd);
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

  std::vector<std::string> statements;
  for (auto &conv : convertors)
  {
    if (!conv || conv->check())
      DBUG_RETURN(true);

    std::string sql= conv->translate();
    if (!sql.empty())
      statements.push_back(std::move(sql));
  }

  const bool changes= !statements.empty();

  /* A single MariaDB ALTER TABLE can produce multiple DuckDB statements.
     Execute the generated operations atomically on a dedicated connection. */
  auto con= myduck::DuckdbManager::CreateConnection();
  if (!con)
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC,
             "DuckDB connection is not available", "DuckDB");
    DBUG_RETURN(true);
  }

  if (table->found_next_number_field)
    return_ids(*con);

  std::string pk_exprs;
  if (get_pk_index_exprs(*con, schema_name, table_name, pk_exprs))
    DBUG_RETURN(true);
  if (changes && !pk_exprs.empty())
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

  bool has_keys= false;
  if (table_in_foreign_key(thd, table, &has_keys))
    DBUG_RETURN(true);
  try
  {
    if (has_keys && lock_own_parents(thd, *con, schema_name, table_name,
                                     MDL_SHARED_UPGRADABLE))
      DBUG_RETURN(true);
  }
  catch (const std::exception &e)
  {
    push_duckdb_query_error(duckdb::ErrorData(e).Message());
    DBUG_RETURN(true);
  }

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

  try
  {
    myduck::set_table_comment(
        *con, schema_name, table_name,
        definition_version(altered_table->s->tabledef_version));
  }
  catch (const std::exception &e)
  {
    myduck::duckdb_query(*con, "ROLLBACK");
    push_duckdb_query_error(duckdb::ErrorData(e).Message());
    DBUG_RETURN(true);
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
                              "backing DuckDB sequence per query. A table "
                              "whose ids are used up by statements with many "
                              "rows reserves up to 16384 at once",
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
                         "Use DOUBLE for DECIMAL precision > 38", NULL, NULL,
                         TRUE);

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

static MYSQL_SYSVAR_SET(log_options, myduck::duckdb_log_options,
                        PLUGIN_VAR_RQCMDARG, "DuckDB operation types to log",
                        NULL, NULL, 0, &myduck::log_options_typelib);

/* ---- Session variables (propagated per-connection) ---- */

static MYSQL_THDVAR_ULONG(
    lock_wait_timeout, PLUGIN_VAR_RQCMDARG,
    "How many seconds an UPDATE, DELETE, REPLACE, INSERT IGNORE or INSERT ... "
    "ON DUPLICATE KEY UPDATE that starts a transaction waits for another "
    "transaction that has changed the same rows",
    NULL, NULL, 50, 0, 31536000, 0);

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
    MYSQL_SYSVAR(log_options),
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
