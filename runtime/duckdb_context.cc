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
#include "wal_group_sync.h"
#include "duckdb_charset_collation.h"
#include "duckdb_config.h"
#include "duckdb_types.h"
#include "duckdb_handler_errors.h"
#include "duckdb_timezone.h"
#include "mariadb_dialect.h"
#include "duckdb/main/valid_checker.hpp"
#include "duckdb/transaction/meta_transaction.hpp"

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

void DuckdbThdContext::begin_interruptible(duckdb::Connection *con)
{
  std::lock_guard<std::mutex> guard(m_interrupt_mutex);
  m_interruptible= con ? con : m_con.get();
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
}

void DuckdbThdContext::config_duckdb_env(const std::string &schema)
{
  if (schema.empty() || schema == m_current_schema)
    return;

  std::string sql1= "CREATE SCHEMA IF NOT EXISTS " +
                    quote_duckdb_identifier(schema);
  std::string sql2= "USE " + quote_duckdb_identifier(schema);
  m_current_schema= schema;
  m_stmt_cache.clear();

  for (auto &sql : {sql1, sql2})
  {
    auto res= duckdb_query(get_connection(), sql);
    if (res && res->HasError())
      sql_print_warning("DuckDB: config_duckdb_env failed: %s (sql=%s)",
                        res->GetError().c_str(), sql.c_str());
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
  auto res= duckdb_query(con, "SELECT count(*) FROM pg_timezone_names() "
                              "WHERE lower(name) = lower(" +
                                  quote_sql_string(zone) + ")");
  if (!res || res->HasError())
    return ZoneCheck::FAILED;
  auto chunk= res->Fetch();
  if (!chunk || chunk->size() == 0)
    return ZoneCheck::FAILED;
  return chunk->GetValue(0, 0).GetValue<int64_t>() > 0 ? ZoneCheck::KNOWN
                                                        : ZoneCheck::UNKNOWN;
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
  /* Variables read by runtime/duckdb_mariadb_tz.cc */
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

  if (!config_sql.empty())
    m_stmt_cache.clear();

  /* Execute all config statements */
  for (auto &sql : config_sql)
  {
    auto res= duckdb_query(get_connection(), sql);
    if (res && res->HasError())
      sql_print_warning("DuckDB: config_duckdb_session failed: %s (sql=%s)",
                        res->GetError().c_str(), sql.c_str());
  }
}

duckdb::PreparedStatement *
DuckdbThdContext::cached_statement(const std::string &query)
{
  uint64_t epoch= stmt_cache_epoch.load();
  if (epoch != m_stmt_cache_epoch)
  {
    m_stmt_cache.clear();
    m_stmt_cache_epoch= epoch;
  }

  auto it= m_stmt_cache.find(query);
  if (it != m_stmt_cache.end())
    return it->second.get();

  duckdb::unique_ptr<duckdb::PreparedStatement> stmt;
  try
  {
    stmt= m_con->Prepare(parse_mariadb_statement(*m_con, query));
  }
  catch (std::exception &)
  {
    return nullptr;
  }
  if (!stmt || stmt->HasError() || stmt->GetNamedParameterMap().size() ||
      stmt->GetStatementType() != duckdb::StatementType::SELECT_STATEMENT)
    return nullptr;
  if (m_stmt_cache.size() >= max_cached_stmts)
    m_stmt_cache.clear();
  return m_stmt_cache.emplace(query, std::move(stmt)).first->second.get();
}

void DuckdbThdContext::drop_cached_statement(const std::string &query)
{
  m_stmt_cache.erase(query);
}

bool DuckdbThdContext::commit_direct(std::string &error_msg)
{
  auto &context= *m_con->context;
  if (!context.transaction.IsAutoCommit() &&
      duckdb::ValidChecker::IsInvalidated(context.ActiveTransaction()))
  {
    error_msg= "the DuckDB transaction was aborted by an earlier error and "
               "is rolled back: " +
               duckdb::ValidChecker::InvalidatedMessage(
                   context.ActiveTransaction());
    stream_open= false;
    duckdb_query(*m_con, "ROLLBACK");
    return true;
  }
  WalGroupCommit group_commit;
  if (stream_open || context.transaction.IsAutoCommit() ||
      duckdb::ValidChecker::IsInvalidated(context.ActiveTransaction()))
  {
    stream_open= false;
    auto result= duckdb_query(*m_con, "COMMIT");
    if (result->HasError())
    {
      error_msg= result->GetError();
      return true;
    }
    return false;
  }
  try
  {
    context.transaction.Commit();
  }
  catch (std::exception &ex)
  {
    error_msg= duckdb::ErrorData(ex).Message();
    return true;
  }
  return false;
}

bool DuckdbThdContext::restart_txn(std::string &error_msg)
{
  if (!m_con->HasActiveTransaction())
    return false;
  try
  {
    m_con->context->transaction.Commit();
    m_con->SetAutoCommit(false);
  }
  catch (std::exception &ex)
  {
    error_msg= duckdb::ErrorData(ex).Message();
    return true;
  }
  stream_open= false;
  return false;
}

DeltaAppender *DuckdbThdContext::get_appender(TABLE *table)
{
  if (m_appenders && table == m_cached_table &&
      table->s == m_cached_share && m_appenders->epoch() == m_cached_epoch &&
      !m_cached_appender->idle())
    return m_cached_appender;

  if (!m_appenders)
    m_appenders= std::make_unique<DeltaAppenders>(m_con);

  DatabaseTableNames dt(table->s->normalized_path.str);
  std::string db= dt.db_name;
  std::string tb= dt.table_name;

  DeltaAppender *appender= m_appenders->get_appender(
      db, tb, batch_state == BatchState::IN_INSERT_ONLY_BATCH && !force_mixed,
      table,
      !thd_is_replication_applier(table->in_use) &&
          !thd_is_row_injection(table->in_use));
  m_cached_table= appender ? table : nullptr;
  m_cached_share= table->s;
  m_cached_appender= appender;
  m_cached_epoch= m_appenders->epoch();
  return appender;
}

int DuckdbThdContext::appender_key_state(TABLE *table, const uchar *rec)
{
  if (!m_appenders)
    return -1;
  DatabaseTableNames dt(table->s->normalized_path.str);
  DeltaAppender *appender= m_appenders->find_appender(dt.db_name, dt.table_name);
  return appender ? appender->key_state(table, rec) : -1;
}

int DuckdbThdContext::append_row_insert(TABLE *table,
                                        const MY_BITMAP *blob_map)
{
  DeltaAppender *delta= get_appender(table);
  return delta ? delta->append_row_insert(table, 0, blob_map)
               : HA_DUCKDB_APPEND_ERROR;
}

int DuckdbThdContext::append_row_update(TABLE *table, const uchar *old_row)
{
  DeltaAppender *delta= get_appender(table);
  return delta ? delta->append_row_update(table, 0, old_row)
               : HA_DUCKDB_APPEND_ERROR;
}

int DuckdbThdContext::append_row_delete(TABLE *table, const uchar *old_row)
{
  DeltaAppender *delta= get_appender(table);
  return delta ? delta->append_row_delete(table, 0, old_row)
               : HA_DUCKDB_APPEND_ERROR;
}

bool DuckdbThdContext::prune_gtid_pos_tables(
    const std::vector<std::string> &tables, std::string &error_msg)
{
  for (const auto &tb : tables)
  {
    std::string t= quote_duckdb_identifier(std::string("mysql")) + "." +
                   quote_duckdb_identifier(tb);
    auto r= duckdb_query(*m_con, "DELETE FROM " + t +
                                     " WHERE sub_id < (SELECT max(m.sub_id) "
                                     "FROM " + t + " m WHERE m.domain_id = " +
                                     t + ".domain_id)");
    if (r->HasError())
    {
      error_msg= r->GetError();
      return true;
    }
  }
  return false;
}

bool thd_is_replication_applier(THD *thd)
{
  return thd->rgi_slave != nullptr;
}

void thd_applier_gtid(THD *thd, uint32 *domain, ulonglong *server,
                      ulonglong *seq)
{
  *domain= thd->variables.gtid_domain_id;
  *server= thd->variables.server_id;
  *seq= thd->variables.gtid_seq_no;
}

int thd_wait_prior_commit(THD *thd) { return thd->wait_for_prior_commit(); }

bool thd_other_rw_engine(THD *thd, const handlerton *self)
{
  for (Ha_trx_info *ha= thd->transaction->all.ha_list; ha; ha= ha->next())
    if (ha->ht() != self && ha->is_trx_read_write())
      return true;
  for (Ha_trx_info *ha= thd->transaction->stmt.ha_list; ha; ha= ha->next())
    if (ha->ht() != self && ha->is_trx_read_write())
      return true;
  return false;
}

bool thd_is_row_injection(THD *thd)
{
  return thd->lex->is_stmt_row_injection();
}

bool thd_dml_has_order_or_limit(THD *thd)
{
  SELECT_LEX *sl= thd->lex->first_select_lex();
  return sl->order_list.elements || sl->limit_params.explicit_limit;
}

static bool decimal_math_overflows_in_duckdb(Item_func_or_sum *func)
{
  LEX_CSTRING name= func->func_name_cstring();
  Item **args= func->arguments();
  uint count= func->argument_count();
  if (count != 2 || func->result_type() != DECIMAL_RESULT ||
      name.length != 1 || !strchr("+-*", name.str[0]) ||
      func->decimal_precision() <= 18)
    return false;
  uint scale= 0, int_digits= 0;
  for (uint i= 0; i < count; i++)
  {
    Item *arg= args[i];
    if ((arg->result_type() != DECIMAL_RESULT &&
         arg->result_type() != INT_RESULT) ||
        arg->decimal_precision() > 18)
      return false;
    uint arg_scale= arg->result_type() == INT_RESULT ? 0 : arg->decimals;
    scale= name.str[0] == '*' ? scale + arg_scale : MY_MAX(scale, arg_scale);
    int_digits= MY_MAX(int_digits, arg->decimal_precision() - arg_scale);
  }
  return scale > 18 || 18 - scale < int_digits;
}

static bool narrow_decimal_math(Item *item)
{
  if (!item || !item->fixed())
    return false;
  item= item->real_item();
  if (item->type() == Item::COND_ITEM)
  {
    List_iterator_fast<Item> it(*static_cast<Item_cond *>(item)->argument_list());
    for (Item *arg; (arg= it++);)
      if (narrow_decimal_math(arg))
        return true;
    return false;
  }
  if (item->type() != Item::FUNC_ITEM && item->type() != Item::SUM_FUNC_ITEM &&
      item->type() != Item::WINDOW_FUNC_ITEM)
    return false;
  Item_func_or_sum *func= static_cast<Item_func_or_sum *>(item);
  if (item->type() == Item::FUNC_ITEM && decimal_math_overflows_in_duckdb(func))
    return true;
  Item **args= func->arguments();
  for (uint i= 0; i < func->argument_count(); i++)
    if (narrow_decimal_math(args[i]))
      return true;
  return false;
}

static bool join_list_has_narrow_decimal_math(List<TABLE_LIST> *list)
{
  List_iterator_fast<TABLE_LIST> it(*list);
  for (TABLE_LIST *tl; (tl= it++);)
  {
    if (narrow_decimal_math(tl->on_expr))
      return true;
    if (tl->nested_join &&
        join_list_has_narrow_decimal_math(&tl->nested_join->join_list))
      return true;
  }
  return false;
}

static bool order_has_narrow_decimal_math(ORDER *order)
{
  for (; order; order= order->next)
    if (narrow_decimal_math(*order->item))
      return true;
  return false;
}

bool thd_has_narrow_decimal_math(THD *thd)
{
  List_iterator_fast<Item> values(thd->lex->value_list);
  for (Item *value; (value= values++);)
    if (narrow_decimal_math(value))
      return true;
  for (SELECT_LEX *sl= thd->lex->all_selects_list; sl;
       sl= sl->next_select_in_list())
  {
    List_iterator_fast<Item> items(sl->item_list);
    for (Item *item; (item= items++);)
      if (narrow_decimal_math(item))
        return true;
    if (narrow_decimal_math(sl->where) || narrow_decimal_math(sl->having) ||
        order_has_narrow_decimal_math(sl->group_list.first) ||
        order_has_narrow_decimal_math(sl->order_list.first) ||
        join_list_has_narrow_decimal_math(&sl->top_join_list))
      return true;
  }
  return false;
}

bool thd_reads_table_only(THD *thd, const TABLE_SHARE *share)
{
  if (thd->locked_tables_mode != LTM_NONE || thd->in_sub_stmt)
    return false;
  for (TABLE_LIST *tl= thd->lex->query_tables; tl; tl= tl->next_global)
    if (tl->table && tl->table->s == share && tl->lock_type >= TL_FIRST_WRITE)
      return false;
  return true;
}

static bool key_part_eq_const(const Item *cond, const Field *field)
{
  if (cond->type() != Item::FUNC_ITEM ||
      static_cast<const Item_func *>(cond)->functype() != Item_func::EQ_FUNC)
    return false;
  Item **args= static_cast<const Item_func *>(cond)->arguments();
  for (int i= 0; i < 2; i++)
  {
    Item *f= args[i]->real_item();
    Item *v= args[1 - i];
    if (f->type() == Item::FIELD_ITEM &&
        static_cast<Item_field *>(f)->field == field && v->const_item() &&
        !v->with_subquery() && !v->is_expensive() &&
        v->cmp_type() == INT_RESULT)
      return true;
  }
  return false;
}

bool cond_fixes_key(const Item *cond, const KEY *key)
{
  for (uint j= 0; j < key->user_defined_key_parts; j++)
  {
    const Field *field= key->key_part[j].field;
    bool fixed= key_part_eq_const(cond, field);
    if (!fixed && cond->type() == Item::COND_ITEM &&
        static_cast<const Item_cond *>(cond)->functype() ==
            Item_func::COND_AND_FUNC)
    {
      List_iterator<Item> it(
          *const_cast<Item_cond *>(static_cast<const Item_cond *>(cond))
               ->argument_list());
      while (Item *c= it++)
        if ((fixed= key_part_eq_const(c, field)))
          break;
    }
    if (!fixed)
      return false;
  }
  return true;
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
