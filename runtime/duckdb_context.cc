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
#include <my_global.h>
#include "sql_class.h"
#include "log.h"

#undef UNKNOWN

#include "duckdb_context.h"
#include "duckdb_charset_collation.h"
#include "duckdb_config.h"
#include "duckdb_types.h"
#include "duckdb_handler_errors.h"
#include "duckdb_timezone.h"
#include "../ha_duckdb.h"
#include "duckdb/main/client_context.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_search_path.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/valid_checker.hpp"

#include <algorithm>
#include <vector>

extern handlerton *duckdb_hton;

namespace myduck
{

static void push_duckdb_warning(THD *thd, std::string &warn_msg)
{
  if (warn_msg.empty())
    return;
  push_warning_printf(thd, Sql_condition::WARN_LEVEL_WARN, ER_UNKNOWN_ERROR,
                      "DuckDB: %s", warn_msg.c_str());
  warn_msg.clear();
}

static std::string disabled_optimizers_to_string(ulonglong val)
{
  std::string result;
  for (uint i= 0; disabled_optimizers_names[i] != NullS; i++)
  {
    if (val & (1ULL << i))
    {
      if (!result.empty())
        result+= ',';
      result+= disabled_optimizers_names[i];
    }
  }
  return result;
}

DuckdbThdContext *get_thd_context(THD *thd)
{
  auto *ctx=
      static_cast<DuckdbThdContext *>(thd_get_ha_data(thd, duckdb_hton));
  if (!ctx)
  {
    ctx= new DuckdbThdContext();
    thd_set_ha_data(thd, duckdb_hton, ctx);
  }
  return ctx;
}

bool DuckdbThdContext::duckdb_trans_invalidated() const
{
  try
  {
    if (!m_con || !m_con->HasActiveTransaction())
      return false;
    return duckdb::ValidChecker::IsInvalidated(
        m_con->context->ActiveTransaction());
  }
  catch (...)
  {
    return true;
  }
}

void DuckdbThdContext::record_select_pushdown_rejection(THD *thd,
                                                       const char *reason)
{
  if (thd->lex->sql_command != SQLCOM_SELECT &&
      thd->lex->sql_command != SQLCOM_INSERT_SELECT)
    return;

  if (m_select_rejection_query_id != thd->query_id ||
      m_select_rejection_reason.empty())
  {
    m_select_rejection_query_id= thd->query_id;
    m_select_rejection_reason= reason;
  }
}

void DuckdbThdContext::warn_select_fallback(THD *thd)
{
  if ((thd->lex->sql_command != SQLCOM_SELECT &&
       thd->lex->sql_command != SQLCOM_INSERT_SELECT) ||
      (m_select_fallback_warned &&
       m_select_fallback_warning_query_id == thd->query_id))
    return;

  m_select_fallback_warned= true;
  m_select_fallback_warning_query_id= thd->query_id;
  const char *reason=
      m_select_rejection_query_id == thd->query_id &&
              !m_select_rejection_reason.empty()
          ? m_select_rejection_reason.c_str()
          : "query was not selected for pushdown";
  Abort_on_warning_instant_set warning_scope(thd, false);
  push_warning_printf(thd, Sql_condition::WARN_LEVEL_WARN, ER_UNKNOWN_ERROR,
                      "DuckDB: falling back to MariaDB row-by-row execution "
                      "(%s)", reason);
}

void DuckdbThdContext::begin_interruptible(duckdb::Connection *con)
{
  std::lock_guard<std::mutex> guard(m_interrupt_mutex);
  m_interruptible= con ? con : m_con.get();
  if (m_interruptible)
    m_interruptible->context->ClearInterrupt();
}

void DuckdbThdContext::interrupt_if_killed(THD *thd)
{
  std::lock_guard<std::mutex> guard(m_interrupt_mutex);
  if (m_interruptible && thd->killed)
    m_interruptible->Interrupt();
}

void DuckdbThdContext::end_interruptible()
{
  std::lock_guard<std::mutex> guard(m_interrupt_mutex);
  if (m_interruptible)
    m_interruptible->context->ClearInterrupt();
  m_interruptible= nullptr;
}

void DuckdbThdContext::interrupt()
{
  std::lock_guard<std::mutex> guard(m_interrupt_mutex);
  if (m_interruptible)
    m_interruptible->Interrupt();
  for (THD *reader : m_background_readers)
    kill_background_reader(reader);
}

void DuckdbThdContext::add_background_reader(THD *thd, THD *reader)
{
  std::lock_guard<std::mutex> guard(m_interrupt_mutex);
  m_background_readers.push_back(reader);
  if (thd->killed)
    kill_background_reader(reader);
}

void DuckdbThdContext::remove_background_reader(THD *reader)
{
  std::lock_guard<std::mutex> guard(m_interrupt_mutex);
  m_background_readers.erase(std::remove(m_background_readers.begin(),
                                         m_background_readers.end(), reader),
                             m_background_readers.end());
}

static std::string quote_sql_string(const std::string &str);

static void use_schema(duckdb::Connection &connection,
                       const std::string &schema)
{
  if (schema.empty())
    return;

  try
  {
    /* DuckDB leaves the schema by itself when the session drops it */
    auto &context= *connection.context;
    const auto &paths=
        duckdb::ClientData::Get(context).catalog_search_path->GetSetPaths();
    const std::string current=
        paths.size() == 1 ? paths[0].GetSchema().GetIdentifierName() : "main";
    if (duckdb::StringUtil::CIEquals(current, schema))
      return;

    /* A database without DuckDB tables has no schema, CREATE TABLE makes it */
    bool exists= false;
    context.RunFunctionInTransaction([&]() {
      exists= duckdb::Catalog::GetSchema(
                  context,
                  duckdb::DatabaseManager::GetDefaultDatabase(context),
                  duckdb::Identifier(schema),
                  duckdb::OnEntryNotFound::RETURN_NULL) != nullptr;
    });
    if (!exists && current == "main")
      return;
    auto res= duckdb_query(
        connection, "USE " + (exists ? quote_duckdb_identifier(schema) : "main"));
    if (res->HasError())
    {
      sql_print_warning("DuckDB: USE failed: %s", res->GetError().c_str());
      duckdb_query(connection, "USE main");
    }
  }
  catch (const std::exception &e)
  {
    sql_print_warning("DuckDB: config_duckdb_env failed: %s", e.what());
  }
  catch (...)
  {
    sql_print_warning("DuckDB: config_duckdb_env failed: unknown exception");
  }
}

duckdb::Connection &DuckdbThdContext::parse_connection()
{
  if (!m_parse_con)
    m_parse_con= DuckdbManager::CreateConnection();
  if (!m_parse_con)
    throw duckdb::InvalidInputException("DuckDB connection is not available");
  return *m_parse_con;
}

duckdb::Connection &
DuckdbThdContext::bind_connection(THD *thd, const std::string &schema)
{
  auto &connection= parse_connection();
  use_schema(connection, schema);
  std::string warn_msg;
  const std::string collation=
      get_thd_force_no_collation(thd)
          ? std::string(COLLATION_BINARY)
          : get_duckdb_collation(thd->variables.collation_connection,
                                 warn_msg);
  if (collation != m_parse_collation)
  {
    auto set= connection.Query("SET default_collation = '" + collation + "'");
    if (set->HasError())
      set->GetErrorObject().Throw();
    m_parse_collation= collation;
  }
  return connection;
}

void DuckdbThdContext::config_duckdb_env(const std::string &schema)
{
  if (!m_con || schema.empty() || schema == m_current_schema ||
      duckdb_trans_invalidated())
    return;

  try
  {
    auto listed= duckdb_query(
        get_connection(),
        "SELECT 1 FROM duckdb_schemas() WHERE database_name = current_database() "
        "AND lower(schema_name) = lower(" + quote_sql_string(schema) + ")");
    auto chunk= listed->HasError() ? nullptr : listed->Fetch();
    const bool schema_exists= chunk && chunk->size() > 0;

    std::string sql1= schema_exists ? std::string()
                                    : "CREATE SCHEMA IF NOT EXISTS " +
                                          quote_duckdb_identifier(schema);
    std::string sql2= "USE " + quote_duckdb_identifier(schema);
    m_current_schema= schema;

    for (auto &sql : {sql1, sql2})
    {
      if (sql.empty())
        continue;
      auto res= duckdb_query(get_connection(), sql);
      if (res && res->HasError())
        sql_print_warning("DuckDB: config_duckdb_env failed: %s (sql=%s)",
                          res->GetError().c_str(), sql.c_str());
    }
  }
  catch (const std::exception &e)
  {
    sql_print_warning("DuckDB: config_duckdb_env failed: %s", e.what());
  }
  catch (...)
  {
    sql_print_warning("DuckDB: config_duckdb_env failed: unknown exception");
  }
}

static std::string quote_sql_string(const std::string &str)
{
  std::string quoted= "'";
  for (char c : str)
  {
    quoted+= c;
    if (c == '\'')
      quoted+= c;
  }
  return quoted + "'";
}

enum class ZoneCheck
{
  KNOWN,
  UNKNOWN,
  FAILED
};

/**
  Whether DuckDB's ICU accepts a zone name. Checked with a query rather
  than by trying SET TimeZone: a failing statement aborts an open DuckDB
  transaction. GMT+hh:mm ids come from get_fixed_offset_timezone() and
  are always valid, but pg_timezone_names() does not list them.
*/
static ZoneCheck duckdb_knows_timezone(duckdb::Connection &con,
                                       const std::string &zone)
{
  if (zone.compare(0, 4, "GMT+") == 0 || zone.compare(0, 4, "GMT-") == 0)
    return ZoneCheck::KNOWN;
  try
  {
    auto res= duckdb_query(con, "SELECT count(*) FROM pg_timezone_names() "
                                "WHERE lower(name) = lower(" +
                                    quote_sql_string(zone) + ")");
    if (!res || res->HasError())
      return ZoneCheck::FAILED;
    auto chunk= res->Fetch();
    if (!chunk || chunk->size() == 0)
      return ZoneCheck::FAILED;
    auto val= chunk->GetValue(0, 0);
    if (val.IsNull())
      return ZoneCheck::FAILED;
    return val.GetValue<int64_t>() > 0 ? ZoneCheck::KNOWN
                                       : ZoneCheck::UNKNOWN;
  }
  catch (...)
  {
    return ZoneCheck::FAILED;
  }
}

static bool set_duckdb_timezone(duckdb::Connection &con,
                                const std::string &zone)
{
  std::string sql= "SET TimeZone = " + quote_sql_string(zone);
  auto res= duckdb_query(con, sql);
  if (!res || res->HasError())
  {
    sql_print_warning("DuckDB: config_duckdb_session failed: %s (sql=%s)",
                      res ? res->GetError().c_str() : "no result",
                      sql.c_str());
    return false;
  }
  return true;
}

static bool set_duckdb_variable(duckdb::Connection &con, const char *name,
                                const std::string &sql_value)
{
  auto res= duckdb_query(con, std::string("SET VARIABLE ") + name + " = " +
                                  sql_value);
  return res && !res->HasError();
}

void DuckdbThdContext::config_duckdb_timezone(THD *thd)
{
  /* Variables read by the functions in runtime/duckdb_mariadb_*.cc */
  const ulong week_format= thd->variables.default_week_format;
  if (week_format != m_default_week_format &&
      set_duckdb_variable(get_connection(), "mariadb_default_week_format",
                          std::to_string(week_format)))
    m_default_week_format= week_format;
  if (!m_tz_rules_set &&
      set_duckdb_variable(get_connection(), MARIADB_TZ_RULES_VAR, "true"))
    m_tz_rules_set= true;
  int repeated_later= is_system_timezone(thd) ? 1 : 0;
  if (repeated_later != m_repeated_later &&
      set_duckdb_variable(get_connection(), MARIADB_TZ_REPEATED_LATER_VAR,
                          repeated_later ? "true" : "false"))
    m_repeated_later= repeated_later;
  std::string system_zone= get_system_timezone(thd);
  if (system_zone != m_system_timezone &&
      set_duckdb_variable(get_connection(), MARIADB_SYSTEM_TZ_VAR,
                          quote_sql_string(system_zone)))
    m_system_timezone= system_zone;

  std::string zone= get_timezone_according_thd(thd);
  if (zone == m_current_timezone)
    return;

  if (zone != m_unknown_timezone)
  {
    switch (duckdb_knows_timezone(get_connection(), zone))
    {
    case ZoneCheck::KNOWN:
      if (set_duckdb_timezone(get_connection(), zone))
        m_current_timezone= zone;
      return;
    case ZoneCheck::FAILED:
      return; /* retried on the next statement */
    case ZoneCheck::UNKNOWN:
      m_unknown_timezone= zone;
      break;
    }
  }

  std::string fixed= get_fixed_offset_timezone(thd);
  push_warning_printf(thd, Sql_condition::WARN_LEVEL_WARN, ER_UNKNOWN_ERROR,
                      "DuckDB: unknown time zone '%s', using its current "
                      "offset %s",
                      zone.c_str(), fixed.c_str());
  if (fixed != m_current_timezone &&
      set_duckdb_timezone(get_connection(), fixed))
    m_current_timezone= fixed;
}

void DuckdbThdContext::config_duckdb_session(THD *thd)
{
  if (!m_con)
    return;

  try
  {
    std::vector<std::string> config_sql;

    config_duckdb_timezone(thd);

    /* Collation: force_no_collation overrides to binary (POSIX) */
    std::string warn_msg;
    std::string collation;
    if (get_thd_force_no_collation(thd))
      collation= COLLATION_BINARY;
    else
      collation=
          get_duckdb_collation(thd->variables.collation_connection, warn_msg);
    if (collation != m_collation)
    {
      config_sql.push_back("SET default_collation = '" + collation + "'");
      /* Only warn when collation is explicitly changed, not on initial setup */
      if (!m_collation.empty())
        push_duckdb_warning(thd, warn_msg);
      m_collation= collation;
    }

    /* merge_join_threshold (session) */
    ulonglong mjt= get_thd_merge_join_threshold(thd);
    if (mjt != m_merge_join_threshold)
    {
      config_sql.push_back("SET merge_join_threshold = " + std::to_string(mjt));
      m_merge_join_threshold= mjt;
    }

    /* disabled_optimizers (session) */
    ulonglong dopt= get_thd_disabled_optimizers(thd);
    if (dopt != m_disabled_optimizers)
    {
      std::string val_str= disabled_optimizers_to_string(dopt);
      config_sql.push_back("SET disabled_optimizers = '" + val_str + "'");
      m_disabled_optimizers= dopt;
    }

    /* explain_output (session, only when EXPLAIN) */
    ulong eo= get_thd_explain_output(thd);
    std::string eo_str= explain_output_names[eo];
    if (eo_str != m_explain_output_str)
    {
      config_sql.push_back("SET explain_output = '" + eo_str + "'");
      m_explain_output_str= eo_str;
    }

    /* Execute all config statements */
    for (auto &sql : config_sql)
    {
      auto res= duckdb_query(get_connection(), sql);
      if (res && res->HasError())
        sql_print_warning("DuckDB: config_duckdb_session failed: %s (sql=%s)",
                          res->GetError().c_str(), sql.c_str());
    }
  }
  catch (const std::exception &e)
  {
    sql_print_warning("DuckDB: config_duckdb_session failed: %s", e.what());
  }
  catch (...)
  {
    sql_print_warning("DuckDB: config_duckdb_session failed: unknown exception");
  }
}

bool DuckdbThdContext::undo_statement(std::string &error_msg)
{
  try
  {
    if (!m_statement_started && !m_statement_wrote && !duckdb_trans_invalidated())
      return false;
    if (m_statement_wrote || duckdb_trans_invalidated() ||
        (m_appenders && m_appenders->undo_statement()))
    {
      if (!m_earlier_changes)
      {
        if (!duckdb_trans_rollback(error_msg))
          return false;
        lose_transaction("a failed statement cannot be undone");
        end_statement(false);
        return true;
      }
      lose_transaction("a failed statement cannot be undone alone");
    }
    if (!has_buffered_rows())
      set_batch_state(BatchState::UNDEFINED);
    end_statement(false);
    return false;
  }
  catch (const std::exception &e)
  {
    error_msg= e.what();
    lose_transaction("a failed statement cannot be undone");
    end_statement(false);
    return true;
  }
}

void DuckdbThdContext::lose_transaction(const char *reason)
{
  try
  {
    if (m_con && m_con->context->transaction.HasActiveTransaction() &&
        !duckdb_trans_invalidated())
      duckdb::ValidChecker::Invalidate(m_con->context->ActiveTransaction(),
                                       reason);
  }
  catch (...)
  {
  }
  if (m_appenders)
    m_appenders->discard_all();
  set_batch_state(BatchState::UNDEFINED);
}

bool DuckdbThdContext::reads_buffered_rows(const TABLE_LIST *tables) const
{
  for (const TABLE_LIST *list= tables; list; list= list->next_global)
  {
    if (list->derived || list->view)
      continue;
    if (!list->table)
      return true;
    if (list->table->file->ht != duckdb_hton)
      continue;
    DatabaseTableNames dt(list->table->s->normalized_path.str);
    if (m_appenders->has(dt.db_name, dt.table_name))
      return true;
  }
  return false;
}

bool DuckdbThdContext::switches_order(const TABLE *table, bool in_order) const
{
  if (!has_buffered_rows() || !m_appenders->has_order(!in_order))
    return false;
  DatabaseTableNames dt(table->s->normalized_path.str);
  return m_appenders->has_order(dt.db_name, dt.table_name, !in_order);
}

bool DuckdbThdContext::rewrite_table(TABLE *table)
{
  DatabaseTableNames dt(table->s->normalized_path.str);
  const bool replaces= m_appenders->replaces_stored_rows(dt.db_name,
                                                         dt.table_name);
  m_statement_wrote|=
      m_statement_started && m_appenders->has_statement_rows();
  std::string error_msg;
  if (m_appenders->flush_one(dt.db_name, dt.table_name, error_msg))
  {
    lose_transaction("the batch could not be written");
    report_batch_error(current_thd, error_msg, HA_DUCKDB_APPEND_ERROR);
    return true;
  }
  if (!replaces)
    return false;
  DeltaAppender *delta= get_appender(table);
  if (delta)
    delta->allow_replace();
  return !delta;
}

static ulonglong cache_id(const TABLE *table)
{
  return table->s->tmp_table ? DeltaAppenders::NO_TABLE
                             : table->s->table_map_id;
}

DeltaAppender *DuckdbThdContext::find_appender(TABLE *table) const
{
  if (!m_appenders)
    return nullptr;
  if (DeltaAppender *last= m_appenders->last_of(cache_id(table)))
    return last;
  DatabaseTableNames names(table->s->normalized_path.str);
  DeltaAppender *found= m_appenders->find(names.db_name, names.table_name);
  if (found)
    m_appenders->remember(cache_id(table), found);
  return found;
}

void DuckdbThdContext::record_keys(TABLE *table)
{
  if (!m_appenders)
    m_appenders= std::make_unique<DeltaAppenders>(m_con);
  DatabaseTableNames names(table->s->normalized_path.str);
  m_appenders->record_keys(names.db_name, names.table_name);
}

DeltaAppender *DuckdbThdContext::get_appender(TABLE *table)
{
  if (!m_con)
    return nullptr;
  try
  {
    if (!m_appenders)
      m_appenders= std::make_unique<DeltaAppenders>(m_con);

    if (DeltaAppender *last= m_appenders->last_of(cache_id(table)))
      return last;

    DatabaseTableNames dt(table->s->normalized_path.str);
    std::string db= dt.db_name;
    std::string tb= dt.table_name;

    DeltaAppender *appender= m_appenders->get_appender(
        db, tb, batch_state == BatchState::IN_INSERT_ONLY_BATCH,
        m_rows_in_order, table);
    if (appender)
      m_appenders->remember(cache_id(table), appender);
    return appender;
  }
  catch (const std::exception &e)
  {
    sql_print_error("DuckDB: get_appender failed: %s", e.what());
    return nullptr;
  }
  catch (...)
  {
    sql_print_error("DuckDB: get_appender failed: unknown exception");
    return nullptr;
  }
}

int DuckdbThdContext::append_row_insert(TABLE *table,
                                        const MY_BITMAP *blob_map)
{
  DeltaAppender *delta= get_appender(table);
  if (!delta)
    return HA_DUCKDB_APPEND_ERROR;
  if (!m_rows_replace)
    return delta->append_row_insert(table, 0, blob_map);
  if (delta->hides_duplicates() &&
      (rewrite_table(table) || !(delta= get_appender(table))))
    return HA_DUCKDB_APPEND_ERROR;
  return delta->append_row_replace(table, 0, blob_map);
}

int DuckdbThdContext::append_row_update(TABLE *table, const uchar *old_row)
{
  DeltaAppender *delta= get_appender(table);
  return delta ? delta->append_row_update(table, 0, old_row, m_rows_in_order)
               : HA_DUCKDB_APPEND_ERROR;
}

int DuckdbThdContext::append_row_delete(TABLE *table)
{
  DeltaAppender *delta= get_appender(table);
  return delta ? delta->append_row_delete(table, 0) : HA_DUCKDB_APPEND_ERROR;
}

bool thd_is_replication_applier(THD *thd)
{
  return thd->rgi_slave != nullptr;
}

bool thd_is_row_injection(THD *thd)
{
  return thd->lex->is_stmt_row_injection();
}

bool thd_is_binlog_row_injection(THD *thd)
{
  return thd->rgi_fake && thd_is_row_injection(thd);
}

bool reject_xa_if_active(THD *thd)
{
  if (!thd->transaction->xid_state.is_explicit_XA())
    return false;

  static const char *xa_state_names[]= {"ACTIVE", "IDLE", "PREPARED",
                                         "ROLLBACK ONLY"};
  my_error(ER_XAER_RMFAIL, MYF(0),
           xa_state_names[thd->transaction->xid_state.get_state_code()]);
  return true;
}

} // namespace myduck
