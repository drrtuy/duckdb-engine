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
#include "rpl_rli.h"

#undef UNKNOWN

#include "duckdb_context.h"
#include "duckdb_charset_collation.h"
#include "duckdb_config.h"
#include "duckdb_types.h"
#include "duckdb_handler_errors.h"
#include "duckdb_log.h"
#include "duckdb_timezone.h"
#include "duckdb_mariadb_tz.h"
#include <thread>
#include "duckdb/catalog/catalog_search_path.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/transaction/duck_transaction.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/main/valid_checker.hpp"
#include "duckdb/transaction/meta_transaction.hpp"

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

bool DuckdbThdContext::changes_data() const
{
  return m_con->context->ActiveTransaction().ModifiedDatabase() != nullptr;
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

duckdb::Connection &DuckdbThdContext::parse_connection()
{
  if (!m_parse_con)
    m_parse_con= DuckdbManager::CreateConnection();
  if (!m_parse_con)
    throw duckdb::InvalidInputException("DuckDB connection is not available");
  return *m_parse_con;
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

void DuckdbThdContext::config_duckdb_env(const std::string &schema)
{
  if (m_con)
    use_schema(*m_con, schema);
}

duckdb::Connection &
DuckdbThdContext::bind_connection(const std::string &schema)
{
  auto &connection= parse_connection();
  use_schema(connection, schema);
  return connection;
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
                                "WHERE lower(name) COLLATE POSIX = "
                                "lower(" +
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

void DuckdbThdContext::keep_row_ids()
{
  auto &context= *m_con->context;
  context.RunFunctionInTransaction([&]() {
    auto &catalog= duckdb::Catalog::GetCatalog(
        context, duckdb::DatabaseManager::GetDefaultDatabase(context));
    duckdb::DuckTransaction::Get(context, catalog)
        .SetModifications(duckdb::DatabaseModificationType::DELETE_DATA);
  });
}

bool DuckdbThdContext::undo_statement(std::string &error_msg)
{
  m_inserted_keys.undo_statement();
  try
  {
    if (!m_statement_started && !m_statement_wrote && !duckdb_trans_invalidated())
      return false;
    if (m_statement_savepoint && !duckdb_trans_invalidated())
    {
      const unsigned number= m_statement_savepoint;
      end_statement(false);
      if (rollback_to_savepoint(number, error_msg))
        return true;
      m_savepoints.release(number);
      return false;
    }
    if (m_statement_wrote || duckdb_trans_invalidated() ||
        (m_appenders && m_appenders->undo_statement()))
    {
      if (!m_earlier_changes)
        return start_again(error_msg);
      if (!duckdb_trans_invalidated())
        duckdb::ValidChecker::Invalidate(
            m_con->context->ActiveTransaction(),
            "a failed statement cannot be undone alone");
      if (m_appenders)
        m_appenders->discard_all();
    }
    if (!has_buffered_rows())
      set_batch_state(BatchState::UNDEFINED);
    end_statement(false);
    return false;
  }
  catch (const std::exception &e)
  {
    error_msg= e.what();
    return true;
  }
}

/** Without changes only the snapshot is lost with the transaction */
bool DuckdbThdContext::rollback_and_go_on(std::string &error_msg,
                                          bool wakes_others)
{
  if (!m_con)
    return true;
  m_restarting= true;
  const bool failed= duckdb_trans_rollback(error_msg, wakes_others);
  m_restarting= false;
  return failed;
}

bool DuckdbThdContext::start_again(std::string &error_msg)
{
  const bool has_read= m_earlier_statements;
  THD *thd= current_thd;
  key_locks.unlock(m_locked_keys);
  if (rollback_and_go_on(error_msg))
    return true;
  if (has_read && thd->tx_isolation >= ISO_REPEATABLE_READ)
    push_warning(thd, Sql_condition::WARN_LEVEL_WARN, ER_UNKNOWN_ERROR,
                 "DuckDB: the transaction sees changes of other sessions from "
                 "now on, because this statement failed");
  return false;
}

/**
  The server repeats a transaction of an applier only a few times, at once, and then
  stops. The other session needs time to end, as long as InnoDB would wait for it.
*/
void DuckdbThdContext::pause_after_conflicts()
{
  THD *thd= current_thd;
  if (!m_conflicts || !thd || !thd->rgi_slave)
    return;
  using std::chrono::milliseconds;
  auto pause= std::min<milliseconds>(
      milliseconds(50) * (1 << std::min(m_conflicts - 1, 10U)),
      std::chrono::seconds(get_thd_lock_wait_timeout(thd)));
  for (const milliseconds step(50); pause.count() > 0 && !thd->killed; pause-= step)
    std::this_thread::sleep_for(std::min(step, pause));
}

/** Whether this is a row event of a parallel applier */
bool DuckdbThdContext::applies_rows()
{
  THD *thd= current_thd;
  return thd && thd->rgi_slave && thd->rgi_slave->is_parallel_exec &&
         thd_is_row_injection(thd);
}

void DuckdbThdContext::register_applier(bool applies_rows)
{
  THD *thd= current_thd;
  m_sees_earlier= m_has_applied_rows= m_restarted_later= false;
  m_applies_in_parallel=
      thd && thd->rgi_slave && thd->rgi_slave->is_parallel_exec;
  if (!m_applies_in_parallel)
    return;
  const wait_for_commit *own= thd->wait_for_commit_ptr;
  m_sees_earlier= !own || !own->waitee.load(std::memory_order_acquire);
  parallel_apply.begin(this, thd, applied_position(thd));
  if (!applies_rows)
    parallel_apply.set_unknown(this);
}

ParallelApply::Position applied_position(const THD *thd)
{
  const rpl_group_info *rgi= thd->rgi_slave;
  return {rgi->parallel_entry, rgi->gtid_sub_id, thd->variables.gtid_seq_no};
}

/** See seen_ticket(). DDL commits in several steps and must see all of them. */
void DuckdbThdContext::note_seen_transactions()
{
  const THD *thd= current_thd;
  if (thd && (sql_command_flags[thd->lex->sql_command] & CF_AUTO_COMMIT_TRANS))
  {
    m_seen_ticket= std::numeric_limits<uint64_t>::max();
    return;
  }
  fix_snapshot(*m_con);
  m_seen_ticket= commit_order.visible_ticket();
}

int DuckdbThdContext::lock_keys(THD *thd, const std::vector<uint64_t> &keys,
                                bool waits)
{
  m_repeats_duplicates|= waits;
  if (m_locked_keys.size() + keys.size() > KeyLocks::MOST)
    return 0;
  waits= waits && m_con && m_locked_keys.empty() && !m_earlier_statements &&
         !m_statement_wrote && !has_buffered_rows() && has_transaction();
  /* Another session could wait for a row that this one has locked in InnoDB */
  for (const auto *list : {&thd->transaction->all, &thd->transaction->stmt})
    for (auto *engine= list->ha_list; waits && engine; engine= engine->next())
      if (engine->ht() != duckdb_hton &&
          !(engine->ht()->flags & HTON_NO_ROLLBACK))
        waits= false;

  const auto end= std::chrono::steady_clock::now() +
                  std::chrono::seconds(get_thd_lock_wait_timeout(thd));
  while (const uint64_t *taken= key_locks.lock(keys, this, m_locked_keys))
  {
    if (!waits)
      return 0;
    if (thd->killed)
      return HA_ERR_ABORTED_BY_USER;
    if (std::chrono::steady_clock::now() >= end)
      return HA_ERR_LOCK_WAIT_TIMEOUT;
    key_locks.wait(*taken, std::chrono::milliseconds(100));
  }
  if (!waits || ended_transactions.count() == m_ended_before)
    return 0;

  /* The row of another transaction can be newer than the snapshot */
  std::string error;
  const bool failed= rollback_and_go_on(error, false);
  m_repeats_duplicates= true;
  if (!failed && !duckdb_trans_begin(error))
    return 0;
  my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC, error.c_str(), "DuckDB");
  return HA_ERR_GENERIC;
}

/**
  BEGIN without a plan, which would take longer than a query of one row. The
  statement itself gives the error if the database cannot be used any more.
*/
bool DuckdbThdContext::begin_in_duckdb(std::string &error_msg)
{
  auto &context= *m_con->context;
  if (duckdb::ValidChecker::IsInvalidated(
          duckdb::DatabaseInstance::GetDatabase(context)))
  {
    error_msg= duckdb_query(*m_con, "BEGIN")->GetError();
    return true;
  }
  if (duckdb_log_options & LOG_DUCKDB_QUERY)
    sql_print_information("DuckDB query: BEGIN");
  context.transaction.SetAutoCommit(false);
  context.transaction.SetInvalidationPolicy(
      duckdb::TransactionInvalidationPolicy::STANDARD_POLICY);
  context.transaction.SetAutoRollback(false);
  return false;
}

bool DuckdbThdContext::begin_undoable_statement(std::string &error_msg)
{
  if (m_statement_savepoint)
    return false;
  if (has_buffered_rows() && flush_appenders(error_msg))
    return true;
  m_statement_savepoint= m_savepoints.set();
  return false;
}

bool DuckdbThdContext::end_undoable_statement(std::string &error_msg)
{
  if (!m_statement_savepoint)
    return false;
  if (has_buffered_rows() && flush_appenders(error_msg))
    return true;
  m_savepoints.release(m_statement_savepoint);
  m_statement_savepoint= 0;
  return false;
}

bool DuckdbThdContext::save_rows(const TABLE *table, RowChange change,
                                 std::string &error_msg)
{
  if (!m_savepoints.are_set())
    return false;
  const DatabaseTableNames names(table->s->normalized_path.str);
  change.db= names.db_name;
  change.table= names.table_name;
  change.key= key_columns(table);
  return m_savepoints.before_change(*m_con, change, error_msg);
}

void DuckdbThdContext::forget_old_savepoints()
{
  const THD *thd= current_thd;
  if (!thd || (!thd->transaction->savepoints && !thd->in_sub_stmt))
    m_savepoints.forget_all();
}

/* Rows in the buffer are younger: SAVEPOINT writes the ones before it */
bool DuckdbThdContext::rollback_to_savepoint(unsigned number,
                                             std::string &error_msg)
{
  m_inserted_keys.may_have_lost_rows();
  m_unchanged_tables.clear();
  /* DuckDB was not in the transaction yet when the server set it */
  if (!number)
  {
    m_savepoints.forget_all();
    return rollback_and_go_on(error_msg);
  }
  if (m_appenders)
    m_appenders->discard_all();
  set_batch_state(BatchState::UNDEFINED);
  return m_savepoints.rollback_to(*m_con, number, error_msg);
}

DeltaAppender *DuckdbThdContext::get_appender(TABLE *table)
{
  if (!m_con)
    return nullptr;
  try
  {
    if (!m_appenders)
      m_appenders= std::make_unique<DeltaAppenders>(m_con, m_savepoints);

    DatabaseTableNames dt(table->s->normalized_path.str);
    std::string db= dt.db_name;
    std::string tb= dt.table_name;

    return m_appenders->get_appender(
        db, tb, batch_state == BatchState::IN_INSERT_ONLY_BATCH &&
            !m_savepoints.are_set(),
        m_rows_in_order, table);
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
  return delta ? delta->append_row_insert(table, 0, blob_map)
               : HA_DUCKDB_APPEND_ERROR;
}

int DuckdbThdContext::append_row_update(TABLE *table, longlong row_id,
                                        const uchar *old_row)
{
  DeltaAppender *delta= get_appender(table);
  return delta ? delta->append_row_update(table, row_id, old_row)
               : HA_DUCKDB_APPEND_ERROR;
}

int DuckdbThdContext::append_row_delete(TABLE *table, longlong row_id)
{
  DeltaAppender *delta= get_appender(table);
  return delta ? delta->append_row_delete(table, row_id) : HA_DUCKDB_APPEND_ERROR;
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
