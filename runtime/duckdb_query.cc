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
#include "log.h"

#undef UNKNOWN

#include "duckdb_query.h"
#include "duckdb/common/exception.hpp"
#include "duckdb_context.h"
#include "duckdb_manager.h"
#include "duckdb_log.h"
#include "mariadb_dialect.h"
#include "duckdb/parser/sql_statement.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/transaction/meta_transaction.hpp"
#include "duckdb/main/client_context.hpp"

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
  /* now() is the start of the DuckDB transaction, in MariaDB of the statement */
  auto &context= *ctx->get_connection().context;
  if (context.transaction.HasActiveTransaction())
    context.transaction.ActiveTransaction().start_timestamp=
        duckdb::Timestamp::FromEpochMicroSeconds(
            (int64_t) thd->start_time * 1000000 + thd->start_time_sec_part);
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

/*
  A string constant that DuckDB cannot convert, or only by changing its value:
  MariaDB compares qty with '' or '1.5' as DOUBLE.
*/
static bool loses_text(duckdb::ClientContext &context,
                       const duckdb::Expression &expression)
{
  if (expression.GetExpressionClass() !=
          duckdb::ExpressionClass::BOUND_FUNCTION ||
      !duckdb::BoundCastExpression::IsCast(expression))
    return false;
  const auto &cast= expression.Cast<duckdb::BoundFunctionExpression>();
  const auto &child= duckdb::BoundCastExpression::Child(cast);
  const auto &type= duckdb::BoundCastExpression::TargetType(cast);
  if (child.GetExpressionClass() != duckdb::ExpressionClass::BOUND_CONSTANT)
    return false;
  const auto &text= child.Cast<duckdb::BoundConstantExpression>().GetValue();
  if (text.type().id() != duckdb::LogicalTypeId::VARCHAR || text.IsNull() ||
      (!type.IsNumeric() && type.id() != duckdb::LogicalTypeId::BOOLEAN &&
       type.id() != duckdb::LogicalTypeId::DATE &&
       type.id() != duckdb::LogicalTypeId::TIME &&
       type.id() != duckdb::LogicalTypeId::TIMESTAMP))
    return false;
  if (type.id() == duckdb::LogicalTypeId::BOOLEAN)
    return true;
  const auto value= text.TryCastAs(context, type);
  if (!value)
    return true;
  if (!type.IsNumeric())
    return false;
  const auto given= text.TryCastAs(context, duckdb::LogicalType::DOUBLE);
  const auto taken= value->TryCastAs(context, duckdb::LogicalType::DOUBLE);
  return !given || !taken || *given != *taken;
}

static bool loses_text_below(duckdb::ClientContext &context,
                             const duckdb::Expression &expression)
{
  bool found= loses_text(context, expression);
  duckdb::ExpressionIterator::EnumerateChildren(
      expression, [&](const duckdb::Expression &child) {
        found= found || loses_text_below(context, child);
      });
  return found;
}

static bool loses_text(duckdb::ClientContext &context,
                       duckdb::LogicalOperator &plan)
{
  bool found= false;
  duckdb::LogicalOperatorVisitor::EnumerateExpressions(
      plan, [&](duckdb::unique_ptr<duckdb::Expression> *expression) {
        found= found || loses_text_below(context, **expression);
      });
  for (auto &child : plan.children)
    found= found || loses_text(context, *child);
  return found;
}

/*
  Finds out if DuckDB knows all functions and types of a query, on a
  connection of its own: a failure can abort the session's transaction.
  Parses the query if that is not done yet.
*/
bool duckdb_can_bind(THD *thd, const std::string &query,
                     duckdb::unique_ptr<duckdb::SQLStatement> &statement,
                     std::string &error)
{
  try
  {
    auto &connection=
        get_thd_context(thd)->bind_connection(get_thd_schema(thd));
    if (!statement)
      statement= parse_mariadb_statement(connection, query);
    auto copy= statement->Copy();
    auto &context= *connection.context;
    context.RunFunctionInTransaction([&]() {
      auto bound= duckdb::Binder::CreateBinder(context)->Bind(*copy);
      if (loses_text(context, *bound.plan))
        error= "a string is compared with another type";
    });
    return error.empty();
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
