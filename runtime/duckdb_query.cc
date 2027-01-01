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
#include "sql_lex.h"
#include "item_func.h"
#include "log.h"

#undef UNKNOWN

#include "mariadb_shape.h"
#include "duckdb_query.h"
#include "duckdb/common/exception.hpp"
#include "duckdb_context.h"
#include "duckdb_manager.h"
#include "duckdb_log.h"
#include "mariadb_dialect.h"
#include "duckdb/parser/sql_statement.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/result_modifier.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/expression/parameter_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/query_node.hpp"
#include <functional>
#include <set>

namespace myduck
{

SqlRegionType scan_sql_region(const std::string &sql, size_t start,
                              bool backslash_escapes, size_t &end)
{
  end= start;
  if (start >= sql.size())
    return SqlRegionType::NONE;

  char c= sql[start];
  if (c == '/' && start + 1 < sql.size() && sql[start + 1] == '*')
  {
    size_t close= sql.find("*/", start + 2);
    if (close == std::string::npos)
    {
      end= sql.size();
      return SqlRegionType::UNTERMINATED;
    }
    end= close + 2;
    return SqlRegionType::COMMENT;
  }

  if (c == '#' ||
      (c == '-' && start + 1 < sql.size() && sql[start + 1] == '-' &&
       (start + 2 == sql.size() ||
        static_cast<unsigned char>(sql[start + 2]) <= ' ')))
  {
    size_t newline= sql.find('\n', start + (c == '#' ? 1 : 2));
    end= newline == std::string::npos ? sql.size() : newline + 1;
    return SqlRegionType::COMMENT;
  }

  if (c != '\'' && c != '"' && c != '`')
    return SqlRegionType::NONE;

  for (size_t i= start + 1; i < sql.size(); i++)
  {
    if (sql[i] == '\\' && backslash_escapes && i + 1 < sql.size())
    {
      i++;
      continue;
    }
    if (sql[i] != c)
      continue;
    if (i + 1 < sql.size() && sql[i + 1] == c)
    {
      i++;
      continue;
    }
    end= i + 1;
    return SqlRegionType::QUOTED;
  }

  end= sql.size();
  return SqlRegionType::UNTERMINATED;
}

bool mariadb_query_has_lexical_mismatch(THD *thd, const char *query, size_t length)
{
  const std::string_view sql(query, length);
  const CHARSET_INFO *charset= thd->charset();
  const std::string_view charset_name(charset->cs_name.str, charset->cs_name.length);
  if (charset->mbminlen > 1)
    return true;
  if (charset_name != "utf8mb4" && charset_name != "utf8mb3" &&
      charset_name != "utf8")
    for (unsigned char c : sql)
      if (c >= 0x80)
        return true;
  auto command= thd->lex->sql_command;
  bool reject_bitwise_xor= command == SQLCOM_UPDATE || command == SQLCOM_UPDATE_MULTI ||
                           command == SQLCOM_DELETE || command == SQLCOM_DELETE_MULTI;
  return mariadb_query_has_lexical_mismatch(
      sql, thd->backslash_escapes(),
      thd->variables.sql_mode & MODE_ANSI_QUOTES, reject_bitwise_xor);
}

/*
  Convert forwarded MariaDB SQL (the raw thd->query() text, plus any
  Item::print() fragments) from backtick-quoted identifiers into DuckDB SQL
  (double-quoted identifiers).

  MariaDB delimits identifiers with backticks and doubles an embedded backtick;
  DuckDB delimits with double quotes and doubles an embedded double quote. A
  naive character-by-character swap breaks identifiers that contain a double
  quote (MDEV-40653) and also corrupts backticks that appear inside string
  literals. Walk the string instead: copy string literals and already
  double-quoted identifiers verbatim, and rewrite only backtick-delimited
  identifiers, escaping any embedded double quote.
*/
static std::string backticks_to_double_quotes(const std::string &sql)
{
  std::string out;
  out.reserve(sql.size());
  const size_t n= sql.size();
  size_t i= 0;

  while (i < n)
  {
    char c= sql[i];
    size_t end;
    SqlRegionType region= scan_sql_region(sql, i, false, end);

    if (region == SqlRegionType::COMMENT ||
        region == SqlRegionType::UNTERMINATED)
    {
      out.append(sql, i, end - i);
      i= end;
      continue;
    }

    /* Single-quoted string literal: copy verbatim ('' and \' escapes). */
    if (region == SqlRegionType::QUOTED && c == '\'')
    {
      out.append(sql, i, end - i);
      i= end;
      continue;
    }

    /* Already double-quoted identifier: copy verbatim ("" escape). */
    if (region == SqlRegionType::QUOTED && c == '"')
    {
      out.append(sql, i, end - i);
      i= end;
      continue;
    }

    /* Backtick identifier: rewrite as a double-quoted identifier. */
    if (region == SqlRegionType::QUOTED && c == '`')
    {
      out.push_back('"');
      for (i++; i + 1 < end; i++)
      {
        char d= sql[i];
        if (d == '`' && i + 2 < end && sql[i + 1] == '`')
        {
          out.push_back('`');
          i++;
          continue;
        }
        if (d == '"')
          out.push_back('"'); /* escape " inside a DuckDB identifier */
        out.push_back(d);
      }
      out.push_back('"');
      i= end;
      continue;
    }

    out.push_back(c);
    i++;
  }

  return out;
}

static void log_query(const std::string &q)
{
  if (myduck::duckdb_log_options & LOG_DUCKDB_QUERY)
    sql_print_information("DuckDB query: %s", q.c_str());
}

static void log_error(const std::string &error)
{
  if (myduck::duckdb_log_options & LOG_DUCKDB_QUERY_RESULT)
    sql_print_information("DuckDB error: %s", error.c_str());
}

duckdb::unique_ptr<duckdb::QueryResult>
duckdb_query(duckdb::Connection &connection, const std::string &query)
{
  try
  {
    const std::string q= backticks_to_double_quotes(query);
    log_query(q);
    auto res= connection.Query(q);
    if (res->HasError())
      log_error(res->GetError());
    return res;
  }
  catch (duckdb::Exception &e)
  {
    return duckdb::make_uniq<duckdb::QueryResult>(duckdb::ErrorData(e.what()));
  }
  catch (std::exception &e)
  {
    return duckdb::make_uniq<duckdb::QueryResult>(duckdb::ErrorData(e.what()));
  }
  catch (...)
  {
    return duckdb::make_uniq<duckdb::QueryResult>(
        duckdb::ErrorData("unknown exception"));
  }
}

static duckdb::unique_ptr<DuckdbChunkStream>
stream_mariadb_query(duckdb::Connection &connection, const std::string &query,
                     std::string &error,
                     duckdb::unique_ptr<duckdb::SQLStatement> statement)
{
  if (myduck::duckdb_log_options & LOG_DUCKDB_QUERY)
    sql_print_information("DuckDB query: %s", query.c_str());

  try
  {
    /*
      Submit() + QueryResultStream keeps the result streaming: chunks are
      produced as the caller fetches them. Connection::Query() would run the
      query to completion and retain the whole result first.
    */
    if (!statement)
      statement= parse_mariadb_statement(connection, query);
    auto res= connection.Submit(std::move(statement));
    if (res->HasError())
      error= res->GetError();
    else
      return duckdb::make_uniq<DuckdbChunkStream>(std::move(res));
  }
  catch (std::exception &e)
  {
    error= duckdb::ErrorData(e).Message();
  }
  catch (...)
  {
    error= "unknown exception";
  }

  log_error(error);
  return nullptr;
}

duckdb::unique_ptr<DuckdbChunkStream>
duckdb_stream_mariadb_query(duckdb::Connection &connection, const std::string &query,
                            std::string &error)
{
  return stream_mariadb_query(connection, query, error, nullptr);
}

static std::string get_thd_schema(THD *thd)
{
  if (thd->db.str && thd->db.length > 0)
    return std::string(thd->db.str, thd->db.length);
  return {};
}

static const char lexical_mismatch_error[]=
    "Unsafe MariaDB lexical mismatch in forwarded SQL";

static duckdb::Connection &prepare_thd_connection(THD *thd, bool need_config)
{
  auto *ctx= get_thd_context(thd);
  if (!ctx || !ctx->has_connection())
    throw duckdb::InvalidInputException("DuckDB connection is not available");

  if (need_config)
  {
    ctx->config_duckdb_env(get_thd_schema(thd));
    ctx->config_duckdb_session(thd);
  }
  return ctx->get_connection();
}

duckdb::unique_ptr<duckdb::QueryResult>
duckdb_query(THD *thd, const std::string &query, bool need_config)
{
  try
  {
    if (mariadb_query_has_lexical_mismatch(thd, query.data(), query.size()))
      return duckdb::make_uniq<duckdb::QueryResult>(
          duckdb::ErrorData(lexical_mismatch_error));

    return duckdb_query(prepare_thd_connection(thd, need_config), query);
  }
  catch (std::exception &e)
  {
    return duckdb::make_uniq<duckdb::QueryResult>(duckdb::ErrorData(e.what()));
  }
  catch (...)
  {
    return duckdb::make_uniq<duckdb::QueryResult>(
        duckdb::ErrorData("unknown exception"));
  }
}

bool sort_by_position(duckdb::SQLStatement &statement, size_t index,
                      duckdb::vector<duckdb::Value> labels)
{
  auto &node= *statement.Cast<duckdb::SelectStatement>().node;
  for (auto &modifier : node.modifiers)
  {
    if (modifier->type != duckdb::ResultModifierType::ORDER_MODIFIER)
      continue;
    auto &orders= modifier->Cast<duckdb::OrderModifier>().orders;
    if (index >= orders.size() ||
        orders[index].expression->GetExpressionClass() !=
            duckdb::ExpressionClass::COLUMN_REF)
      return false;
    duckdb::vector<duckdb::unique_ptr<duckdb::ParsedExpression>> arguments;
    arguments.push_back(duckdb::ConstantExpression::FromValue(
        duckdb::Value::LIST(duckdb::LogicalType::VARCHAR, std::move(labels))));
    arguments.push_back(std::move(orders[index].expression));
    orders[index].expression= duckdb::make_uniq<duckdb::FunctionExpression>(
        "list_position", std::move(arguments));
    return true;
  }
  return false;
}

namespace
{
void find_text_cast(const Item *item, void *found)
{
  Item *node= const_cast<Item *>(item);
  if (!node || node->type() != Item::FUNC_ITEM)
    return;
  Item_func *function= static_cast<Item_func *>(node);
  if (!function->argument_count() ||
      function->arguments()[0]->cmp_type() != STRING_RESULT)
    return;
  const LEX_CSTRING name= function->func_name_cstring();
  for (const char *cast :
       {"cast_as_signed", "cast_as_unsigned", "decimal_typecast",
        "float_typecast", "double_typecast"})
    if (!strcmp(name.str, cast))
      *static_cast<bool *>(found)= true;
}

bool has_text_cast(Item *item)
{
  bool found= false;
  if (item)
    item->traverse_cond(find_text_cast, &found, Item::PREFIX);
  return found;
}

bool has_text_cast(List<Item> &items)
{
  List_iterator_fast<Item> it(items);
  while (Item *item= it++)
    if (has_text_cast(item))
      return true;
  return false;
}

bool has_text_cast(const SQL_I_List<ORDER> &orders)
{
  for (ORDER *order= orders.first; order; order= order->next)
    if (has_text_cast(*order->item))
      return true;
  return false;
}

}

bool statement_casts_explicitly()
{
  THD *thd= current_thd;
  if (!thd)
    return false;
  LEX *lex= thd->lex;
  if (has_text_cast(lex->value_list) || has_text_cast(lex->update_list))
    return true;
  for (SELECT_LEX *sl= lex->all_selects_list; sl;
       sl= sl->next_select_in_list())
  {
    if (has_text_cast(sl->item_list) || has_text_cast(sl->where) ||
        has_text_cast(sl->having) || has_text_cast(sl->group_list) ||
        has_text_cast(sl->order_list))
      return true;
    List_iterator_fast<TABLE_LIST> tables(sl->leaf_tables);
    while (TABLE_LIST *table= tables++)
      for (TABLE_LIST *joined= table; joined; joined= joined->embedding)
        if (has_text_cast(joined->on_expr))
          return true;
  }
  return false;
}

bool statement_stops_at_bad_text()
{
  const THD *thd= current_thd;
  return !thd || (thd->lex->sql_command != SQLCOM_SELECT &&
                  thd->lex->sql_command != SQLCOM_DELETE &&
                  thd->lex->sql_command != SQLCOM_DELETE_MULTI);
}

bool bind_statement_parameters(duckdb::QueryNode &node,
                               duckdb::SQLStatement &statement,
                               const std::vector<duckdb::Value> &parameters,
                               bool *typed_text)
{
  const size_t expected= statement.named_param_map.size();
  if (expected != parameters.size())
    return false;
  std::set<duckdb::idx_t> bound;
  bool compared= false;
  std::function<void(duckdb::unique_ptr<duckdb::ParsedExpression> &)> bind=
      [&](duckdb::unique_ptr<duckdb::ParsedExpression> &expression) {
        if (expression->GetExpressionClass() ==
            duckdb::ExpressionClass::PARAMETER)
        {
          const auto entry= statement.named_param_map.find(
              expression->Cast<duckdb::ParameterExpression>().Identifier());
          if (entry == statement.named_param_map.end() || !entry->second ||
              entry->second > parameters.size())
            return;
          const duckdb::idx_t parameter= entry->second;
          duckdb::unique_ptr<duckdb::ParsedExpression> value=
              duckdb::ConstantExpression::FromValue(parameters[parameter - 1]);
          if (typed_text && !compared &&
              parameters[parameter - 1].type().id() ==
                                duckdb::LogicalTypeId::VARCHAR)
          {
            value= duckdb::make_uniq<duckdb::CastExpression>(
                duckdb::LogicalType::VARCHAR, std::move(value));
            *typed_text= true;
          }
          value->SetAlias(expression->GetAlias());
          expression= std::move(value);
          bound.insert(parameter);
          return;
        }
        const bool outer= compared;
        compared=
            expression->GetExpressionClass() ==
                duckdb::ExpressionClass::COMPARISON ||
            expression->GetExpressionClass() ==
                duckdb::ExpressionClass::BETWEEN ||
            expression->GetExpressionType() ==
                duckdb::ExpressionType::COMPARE_IN ||
            expression->GetExpressionType() ==
                duckdb::ExpressionType::COMPARE_NOT_IN;
        duckdb::ParsedExpressionIterator::EnumerateChildren(*expression, bind);
        compared= outer;
        if (expression->GetExpressionClass() ==
            duckdb::ExpressionClass::SUBQUERY)
          duckdb::ParsedExpressionIterator::EnumerateQueryNodeChildren(
              *expression->Cast<duckdb::SubqueryExpression>()
                   .SubqueryMutable()
                   ->node,
              bind);
      };
  duckdb::ParsedExpressionIterator::EnumerateQueryNodeChildren(node, bind);
  if (bound.size() != expected)
    return false;
  statement.named_param_map.clear();
  return true;
}

bool duckdb_takes_typed_parameters(
    THD *thd, const duckdb::SQLStatement &statement,
    const std::vector<duckdb::Value> &parameters)
{
  auto copy= statement.Copy();
  bool typed= false;
  if (!bind_statement_parameters(
          *copy->Cast<duckdb::SelectStatement>().node, *copy, parameters,
          &typed))
    return false;
  if (!typed)
    return true;
  auto &connection=
      get_thd_context(thd)->bind_connection(thd, get_thd_schema(thd));
  auto &context= *connection.context;
  context.RunFunctionInTransaction(
      [&]() { duckdb::Binder::CreateBinder(context)->Bind(*copy); });
  return true;
}

/*
  Finds out if DuckDB knows all functions and types of a query, on a
  connection of its own: a failure can abort the session's transaction.
  Parses the query if that is not done yet.
*/
bool duckdb_can_bind(THD *thd, const std::string &query, bool bind,
                     const ResultShape &shape,
                     duckdb::unique_ptr<duckdb::SQLStatement> &statement,
                     std::string &error)
{
  try
  {
    auto &connection=
        get_thd_context(thd)->bind_connection(thd, get_thd_schema(thd));
    if (!statement)
      statement= parse_mariadb_statement(connection, query);
    error= shape_mariadb_result(statement->Cast<duckdb::SelectStatement>(),
                                shape);
    if (!error.empty())
      return false;
    if (!bind)
      return true;
    auto copy= statement->Copy();
    auto &context= *connection.context;
    context.RunFunctionInTransaction(
        [&]() { duckdb::Binder::CreateBinder(context)->Bind(*copy); });
    return true;
  }
  catch (std::exception &e)
  {
    error= duckdb::ErrorData(e).Message();
  }
  catch (...)
  {
    error= "unknown exception";
  }
  log_error(error);
  error.resize(std::min(error.size(), error.find('\n')));
  return false;
}

duckdb::unique_ptr<DuckdbChunkStream>
duckdb_stream_mariadb_query(THD *thd, const std::string &query, std::string &error,
                            bool need_config)
{
  return duckdb_stream_mariadb_query(thd, query, error, need_config, nullptr);
}

duckdb::unique_ptr<DuckdbChunkStream>
duckdb_stream_mariadb_query(THD *thd, const std::string &query, std::string &error,
                            bool need_config,
                            duckdb::unique_ptr<duckdb::SQLStatement> statement)
{
  try
  {
    auto &connection= prepare_thd_connection(thd, need_config);
    auto *ctx= get_thd_context(thd);
    /* Opened after the session setup so a kill cannot fail it. */
    ctx->begin_interruptible();
    auto stream= stream_mariadb_query(connection, query, error, std::move(statement));
    ctx->interrupt_if_killed(thd);
    return stream;
  }
  catch (std::exception &e)
  {
    error= duckdb::ErrorData(e).Message();
  }
  catch (...)
  {
    error= "unknown exception";
  }
  log_error(error);
  return nullptr;
}

duckdb::unique_ptr<duckdb::QueryResult>
duckdb_query_interruptible(THD *thd, const std::string &sql)
{
  if (!DuckdbManager::IsInitialized())
    return duckdb::make_uniq<duckdb::QueryResult>(
        duckdb::ErrorData("the DuckDB engine is not initialized"));
  auto connection= DuckdbManager::CreateConnection();
  if (!connection)
    return duckdb::make_uniq<duckdb::QueryResult>(
        duckdb::ErrorData("DuckDB connection is not available"));
  DuckdbThdContext *ctx= nullptr;
  try
  {
    ctx= get_thd_context(thd);
  }
  catch (std::exception &e)
  {
    return duckdb::make_uniq<duckdb::QueryResult>(duckdb::ErrorData(e));
  }
  catch (...)
  {
    return duckdb::make_uniq<duckdb::QueryResult>(
        duckdb::ErrorData("unknown exception"));
  }
  log_query(sql);

  duckdb::unique_ptr<duckdb::QueryResult> res;
  ctx->begin_interruptible(connection.get());
  try
  {
    /* Submit() does not run the query, so a pending kill is not lost. */
    res= connection->Submit(sql);
    ctx->interrupt_if_killed(thd);
    res->Complete();
  }
  catch (std::exception &e)
  {
    res= duckdb::make_uniq<duckdb::QueryResult>(duckdb::ErrorData(e));
  }
  catch (...)
  {
    res= duckdb::make_uniq<duckdb::QueryResult>(
        duckdb::ErrorData("unknown exception"));
  }
  ctx->end_interruptible();
  if (res->HasError())
    log_error(res->GetError());
  return res;
}

duckdb::unique_ptr<duckdb::QueryResult>
duckdb_query(const std::string &query)
{
  if (!DuckdbManager::IsInitialized())
    return duckdb::make_uniq<duckdb::QueryResult>(
        duckdb::ErrorData("the DuckDB engine is not initialized"));
  auto connection= DuckdbManager::CreateConnection();
  if (!connection)
    return duckdb::make_uniq<duckdb::QueryResult>(
        duckdb::ErrorData("DuckDB connection is not available"));
  return duckdb_query(*connection, query);
}

} // namespace myduck
