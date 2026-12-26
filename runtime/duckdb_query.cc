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

#include <cmath>
#include <set>
#include "duckdb/common/exception.hpp"
#include "duckdb_context.h"
#include "duckdb_manager.h"
#include "duckdb_log.h"
#include "duckdb_mariadb_collation.h"
#include "duckdb_mariadb_tz.h"
#include "duckdb_plan_bounds.h"
#include "duckdb_unsuitable_text.h"
#include "mariadb_statement.h"
#include "mariadb_checks.h"
#include "mariadb_dialect.h"
#include "duckdb/parser/sql_statement.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/operator/logical_recursive_cte.hpp"
#include "re2/re2.h"
#include "duckdb/transaction/meta_transaction.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/prepared_statement_data.hpp"
#include "duckdb/parser/statement/update_statement.hpp"
#include "duckdb/parser/query_node/update_query_node.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/parameter_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/query_node/delete_query_node.hpp"
#include "duckdb/parser/statement/delete_statement.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/common/string_util.hpp"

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

bool mariadb_query_has_lexical_mismatch(THD *thd, const char *query,
                                        size_t length, bool standard_strings)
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
      sql, !standard_strings && thd->backslash_escapes(),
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

bool commit_transaction(duckdb::Connection &connection, std::string &error)
{
  log_query("COMMIT");
  try
  {
    connection.Commit();
    return false;
  }
  catch (const std::exception &e)
  {
    const duckdb::ErrorData data(e);
    if (duckdb::Exception::InvalidatesDatabase(data.Type()))
      duckdb::ValidChecker::Invalidate(
          duckdb::DatabaseInstance::GetDatabase(*connection.context),
          data.RawMessage());
    error= data.Message();
  }
  log_error(error);
  return true;
}

/* What duckdb_can_bind() has found out for the statement that comes next */
static thread_local struct
{
  const duckdb::SQLStatement *statement= nullptr;
  DecimalPlan decimals;
} last_bound;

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
    /* An error of throw_out_of_range() leaves the transaction as it is */
    if (connection.context->transaction.HasActiveTransaction())
      connection.context->transaction.SetInvalidationPolicy(
          duckdb::TransactionInvalidationPolicy::
              SYNTACTIC_ERRORS_DO_NOT_INVALIDATE);
    const KeepTextConstants keep;
    const UseDecimalPlan decimals(statement.get() == last_bound.statement
                                      ? last_bound.decimals
                                      : DecimalPlan());
    last_bound.statement= nullptr;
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

/* NOW() has no fraction, CURRENT_TIMESTAMP(6) has */
static bool asks_for_microseconds(THD *thd)
{
  static const char name[]= "CURRENT_TIME";
  const char *end= thd->query() + thd->query_length();
  for (const char *at= thd->query(); at && end - at > 12; at++)
    if ((*at | 32) == 'c' && !strncasecmp(at, name, sizeof(name) - 1))
    {
      while (at < end && (my_isalnum(&my_charset_latin1, *at) || *at == '_'))
        at++;
      while (at < end && my_isspace(&my_charset_latin1, *at))
        at++;
      if (at < end && *at == '(')
        return true;
    }
  return false;
}

static duckdb::Connection &prepare_thd_connection(THD *thd, bool need_config)
{
  auto *ctx= get_thd_context(thd);
  if (!ctx || !ctx->has_connection())
    throw duckdb::InvalidInputException("DuckDB connection is not available");
  /* The schema cannot be set then, and tables would not be found */
  if (ctx->duckdb_trans_invalidated())
    throw duckdb::TransactionException(
        "Current transaction is aborted (please ROLLBACK)");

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
            (int64_t) thd->start_time * 1000000 +
            (asks_for_microseconds(thd) ? thd->start_time_sec_part : 0));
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
    return duckdb::make_uniq<duckdb::QueryResult>(duckdb::ErrorData(e));
  }
  catch (...)
  {
    return duckdb::make_uniq<duckdb::QueryResult>(
        duckdb::ErrorData("unknown exception"));
  }
}

static void use_mariadb_weeks(duckdb::unique_ptr<duckdb::ParsedExpression> &expression)
{
  duckdb::ParsedExpressionIterator::EnumerateChildren(*expression,
                                                      use_mariadb_weeks);
  if (expression->GetExpressionClass() == duckdb::ExpressionClass::SUBQUERY)
    duckdb::ParsedExpressionIterator::EnumerateQueryNodeChildren(
        *expression->Cast<duckdb::SubqueryExpression>().SubqueryMutable()->node,
        use_mariadb_weeks);
  if (expression->GetExpressionClass() != duckdb::ExpressionClass::FUNCTION)
    return;
  auto &function= expression->Cast<duckdb::FunctionExpression>();
  auto &arguments= function.GetArgumentsMutable();
  if (function.FunctionName() != duckdb::Identifier("date_part") ||
      arguments.size() != 2 ||
      !duckdb::StringUtil::CIEquals(arguments[0].GetExpression().ToString(),
                                    "'week'"))
    return;
  duckdb::vector<duckdb::unique_ptr<duckdb::ParsedExpression>> date;
  date.push_back(std::move(arguments[1].GetExpressionMutable()));
  expression=
      duckdb::make_uniq<duckdb::FunctionExpression>("week", std::move(date));
}

/*
  Puts the values of a prepared statement in place of its parameters, as if
  the query had been written with literals. False if one of them is not reached.
*/
bool bind_statement_parameters(duckdb::QueryNode &node,
                               duckdb::SQLStatement &statement,
                               const std::vector<duckdb::Value> &parameters)
{
  const size_t expected= statement.named_param_map.size();
  if (!expected)
    return true;
  if (expected != parameters.size())
    return false;
  std::set<duckdb::idx_t> bound;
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
          auto value= duckdb::ConstantExpression::FromValue(
              parameters[parameter - 1]);
          value->SetAlias(expression->GetAlias());
          expression= std::move(value);
          bound.insert(parameter);
          return;
        }
        duckdb::ParsedExpressionIterator::EnumerateChildren(*expression, bind);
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

/*
  A string constant that DuckDB cannot convert, or only by changing its value:
  MariaDB compares qty with '' or '1.5' as DOUBLE.
*/
static bool is_cast(const duckdb::Expression &expression)
{
  return expression.GetExpressionClass() ==
             duckdb::ExpressionClass::BOUND_FUNCTION &&
         duckdb::BoundCastExpression::IsCast(expression);
}

/* text IN ('5', 10): MariaDB compares each one in its own type */
static bool mixes_text_and_numbers(const duckdb::Expression &expression)
{
  const auto type= expression.GetExpressionType();
  if (type != duckdb::ExpressionType::COMPARE_IN &&
      type != duckdb::ExpressionType::COMPARE_NOT_IN)
    return false;
  duckdb::idx_t children= 0, texts= 0;
  bool numbers= false;
  duckdb::ExpressionIterator::EnumerateChildren(
      expression, [&](const duckdb::Expression &child) {
        children++;
        if (!is_cast(child))
          return;
        const auto &cast= child.Cast<duckdb::BoundFunctionExpression>();
        texts+= duckdb::BoundCastExpression::SourceType(cast).id() ==
                duckdb::LogicalTypeId::VARCHAR;
        numbers|= children == 1 && texts &&
                  duckdb::BoundCastExpression::TargetType(cast).IsNumeric();
      });
  return numbers && texts > 1 && texts < children;
}

enum class TextUse
{
  COMPARED, /* its value counts, also one that is not of this type */
  OPERAND,  /* the function gets the converted value */
  CAST,     /* a CAST of the query, which may round */
  RETURNED  /* its text counts, as in IFNULL(number, '07') */
};

/* DuckDB knows more dates than MariaDB: infinity, epoch, 24:00:00 */
static bool is_special_time(const std::string &text,
                            const duckdb::LogicalType &type)
{
  if (type.id() == duckdb::LogicalTypeId::TIME &&
      text.find('-', 1) != std::string::npos)
    return true;
  /* '01-04-15' is of the year 2001 in MariaDB */
  if (type.id() != duckdb::LogicalTypeId::TIME &&
      std::count_if(text.begin(), text.begin() + std::min<size_t>(text.size(), 4),
                    [](unsigned char c) { return isdigit(c); }) < 4)
    return true;
  for (const char c : text)
    if (((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) && c != 'T')
      return true;
  return text.find("24:00:00") != std::string::npos;
}

static bool loses_text(duckdb::ClientContext &context,
                       const duckdb::Expression &expression, TextUse use)
{
  if (mixes_text_and_numbers(expression))
    return true;
  if (!is_cast(expression))
    return false;
  const auto &cast= expression.Cast<duckdb::BoundFunctionExpression>();
  const auto &child= duckdb::BoundCastExpression::Child(cast);
  const auto &type= duckdb::BoundCastExpression::TargetType(cast);
  const auto &source= duckdb::BoundCastExpression::SourceType(cast);
  if ((type.IsNumeric() && source.IsTemporal()) ||
      (type.IsTemporal() && source.IsNumeric()))
    return true;
  if (duckdb::BoundCastExpression::GetBoundCast(cast).IsNullCast() &&
      source.id() != duckdb::LogicalTypeId::SQLNULL)
    return true;
  /* 'abc' next to bytes. DuckDB reads \x41 as one byte, and no other alphabet. */
  if (type.id() == duckdb::LogicalTypeId::BLOB && child.IsFoldable() &&
      source.id() == duckdb::LogicalTypeId::VARCHAR && !source.IsJSONType())
  {
    duckdb::Value value;
    if (duckdb::ExpressionExecutor::TryEvaluateScalar(context, child, value) &&
        !value.IsNull())
    {
      const std::string text= value.ToString();
      return std::any_of(text.begin(), text.end(), [](unsigned char c) {
        return c == '\\' || c >= 0x80;
      });
    }
  }
  if (type.IsJSONType() || type.id() == duckdb::LogicalTypeId::BLOB)
    return source.id() == duckdb::LogicalTypeId::VARCHAR &&
           !source.IsJSONType();
  if (type.id() == duckdb::LogicalTypeId::INTERVAL)
    return child.ToString().find('.') != std::string::npos;
  /* price = 1e30: no price is that large, but the cast is an error */
  if (type.id() == duckdb::LogicalTypeId::DECIMAL && source.IsNumeric() &&
      child.GetExpressionClass() == duckdb::ExpressionClass::BOUND_CONSTANT)
  {
    duckdb::Value value;
    return use != TextUse::CAST &&
           !duckdb::ExpressionExecutor::TryEvaluateScalar(context, expression,
                                                          value);
  }
  /* MariaDB has NULL for text that is no date, DuckDB an error */
  if (!child.IsFoldable())
    return type.IsTemporal() &&
           (use == TextUse::RETURNED || !is_text_as_time(expression) ||
            (type.id() == duckdb::LogicalTypeId::TIMESTAMP_TZ &&
             use != TextUse::COMPARED)) &&
           (source.id() == duckdb::LogicalTypeId::VARCHAR ||
            source.id() == duckdb::LogicalTypeId::ENUM);
  const bool boolean= type.id() == duckdb::LogicalTypeId::BOOLEAN;
  if (source.id() != duckdb::LogicalTypeId::VARCHAR ||
      (!type.IsNumeric() && !type.IsTemporal() && !boolean))
    return false;
  duckdb::Value text;
  if (!duckdb::ExpressionExecutor::TryEvaluateScalar(context, child, text))
    return true;
  if (text.IsNull())
    return false;
  if (boolean)
    return true;
  double number;
  if (use == TextUse::COMPARED &&
      is_compared_as_double(context, expression, &number))
    return false;
  const auto value= text.TryCastAs(context, type);
  if (!value || (type.IsTemporal() && is_special_time(text.ToString(), type)))
    return true;
  if (use == TextUse::RETURNED)
    return value->ToString() != text.ToString();
  if (!type.IsNumeric())
    return false;
  const auto given= text.TryCastAs(context, duckdb::LogicalType::DOUBLE);
  const auto taken= value->TryCastAs(context, duckdb::LogicalType::DOUBLE);
  if (!given || !taken || !std::isfinite(given->GetValue<double>()))
    return true;
  if (use == TextUse::CAST)
    return type.IsIntegral() && *given != *taken;
  /* A DOUBLE does not tell these numbers apart */
  if (type.IsIntegral() && std::fabs(given->GetValue<double>()) >= 1e15)
    return value->ToString() != text.ToString();
  return *given != *taken;
}

static TextUse use_of_arguments(const duckdb::Expression &expression)
{
  const auto type= expression.GetExpressionType();
  if (duckdb::BoundComparisonExpression::IsComparison(expression) ||
      type == duckdb::ExpressionType::COMPARE_BETWEEN ||
      type == duckdb::ExpressionType::COMPARE_IN ||
      type == duckdb::ExpressionType::COMPARE_NOT_IN)
    return TextUse::COMPARED;
  if (expression.GetExpressionClass() ==
      duckdb::ExpressionClass::BOUND_FUNCTION)
  {
    if (expression.Cast<duckdb::BoundFunctionExpression>()
            .Function()
            .GetName() == duckdb::Identifier(MARIADB_CAST_MARKER))
      return TextUse::CAST;
    return TextUse::OPERAND;
  }
  if (type == duckdb::ExpressionType::OPERATOR_COALESCE ||
      expression.GetExpressionClass() == duckdb::ExpressionClass::BOUND_CASE)
    return TextUse::RETURNED;
  return TextUse::OPERAND;
}

static bool has_integers(const duckdb::Expression &row)
{
  if (row.GetReturnType().InternalType() != duckdb::PhysicalType::STRUCT)
    return false;
  for (const auto &column :
       duckdb::StructType::GetChildTypes(row.GetReturnType()))
    if (!column.second.IsIntegral())
      return false;
  return !is_cast(row) ||
         has_integers(duckdb::BoundCastExpression::Child(
             row.Cast<duckdb::BoundFunctionExpression>()));
}

static bool has_constants(duckdb::ClientContext &context,
                          const duckdb::Expression &row)
{
  duckdb::Value value;
  if (!row.IsFoldable() ||
      !duckdb::ExpressionExecutor::TryEvaluateScalar(context, row, value) ||
      value.IsNull())
    return false;
  for (const auto &column : duckdb::StructValue::GetChildren(value))
    if (column.IsNull())
      return false;
  return true;
}

/*
  DuckDB compares rows as a whole, with another result for NULL and for values
  of different types. A filter gives the same for integers and constants.
*/
static bool compares_rows(duckdb::ClientContext &context,
                          const duckdb::Expression &expression, bool filter)
{
  const auto type= expression.GetExpressionType();
  if (type != duckdb::ExpressionType::COMPARE_IN &&
      type != duckdb::ExpressionType::COMPARE_NOT_IN &&
      !duckdb::BoundComparisonExpression::IsComparison(expression))
    return false;
  bool rows= false, same= filter &&
                          (type == duckdb::ExpressionType::COMPARE_IN ||
                           type == duckdb::ExpressionType::COMPARE_EQUAL);
  size_t count= 0;
  duckdb::ExpressionIterator::EnumerateChildren(
      expression, [&](const duckdb::Expression &operand) {
        rows|= operand.GetReturnType().IsNested();
        same= same && has_integers(operand) &&
              (!count++ || has_constants(context, operand));
      });
  return rows && !same;
}

/* number > ALL (SELECT text), where DuckDB took the MAX() of the text */
static bool orders_numbers_as_text(duckdb::ExpressionType type,
                                   const duckdb::Expression &left,
                                   const duckdb::Expression &right)
{
  return type != duckdb::ExpressionType::COMPARE_EQUAL &&
         (number_as_text(left) || number_as_text(right));
}

static bool is_integer_cast(const duckdb::Expression &expression)
{
  return is_cast(expression) &&
         duckdb::BoundCastExpression::SourceType(
             expression.Cast<duckdb::BoundFunctionExpression>())
             .IsIntegral();
}

static bool is_text_cast(const duckdb::Expression &expression)
{
  return is_cast(expression) &&
         duckdb::BoundCastExpression::SourceType(
             expression.Cast<duckdb::BoundFunctionExpression>())
                 .id() == duckdb::LogicalTypeId::VARCHAR &&
         duckdb::BoundCastExpression::TargetType(
             expression.Cast<duckdb::BoundFunctionExpression>())
                 .id() != duckdb::LogicalTypeId::VARCHAR;
}

/* Patterns that RE2 does not know or reads in another way than PCRE */
static bool is_other_regexp(duckdb::ClientContext &context,
                            const duckdb::BoundFunctionExpression &function)
{
  const auto &name= function.Function().GetName();
  bool finds= false;
  for (const char *finder : {"regexp_instr", "regexp_substr", "regexp_replace"})
    finds|= name == duckdb::Identifier(finder);
  if (!finds && name != duckdb::Identifier("regexp_matches") &&
      name != duckdb::Identifier("regexp_full_match"))
    return false;
  const auto &pattern= *function.GetChildren()[1];
  duckdb::Value value;
  if (!pattern.IsFoldable() ||
      !duckdb::ExpressionExecutor::TryEvaluateScalar(context, pattern, value))
    return true;
  if (value.IsNull())
    return false;
  const std::string text= value.ToString();
  /* Only ASCII letters in RE2, see translate_pattern() */
  if (text.find("[[:") != std::string::npos ||
      (text.find("[:") != std::string::npos &&
       text.find(":]") != std::string::npos))
    return true;
  for (size_t i= 0; i + 1 < text.size(); i++)
    if (text[i] == '\\' && strchr("wWbBdDsS", text[++i]))
      return true;
  duckdb_re2::RE2::Options options;
  options.set_log_errors(false);
  const duckdb_re2::RE2 re(text, options);
  return !re.ok() || (finds && duckdb_re2::RE2::PartialMatch("", re));
}

/*
  a || b is OR in MariaDB, unless sql_mode has PIPES_AS_CONCAT.
  DATE_FORMAT() is only there for constant formats.
*/
static bool is_not_the_same(duckdb::ClientContext &context,
                            const duckdb::Expression &expression)
{
  if (duckdb::BoundComparisonExpression::IsComparison(expression))
  {
    const auto &comparison= expression.Cast<duckdb::BoundFunctionExpression>();
    /* The rewriter of the plan compares text with a number as DOUBLE only for = */
    if (expression.GetExpressionType() ==
            duckdb::ExpressionType::COMPARE_NOT_DISTINCT_FROM &&
        (is_text_cast(duckdb::BoundComparisonExpression::Left(comparison)) ||
         is_text_cast(duckdb::BoundComparisonExpression::Right(comparison))))
      return true;
    if (orders_numbers_as_text(
            expression.GetExpressionType(),
            duckdb::BoundComparisonExpression::Left(comparison),
            duckdb::BoundComparisonExpression::Right(comparison)))
      return true;
  }
  if (expression.GetExpressionClass() !=
      duckdb::ExpressionClass::BOUND_FUNCTION)
    return false;
  const auto &function= expression.Cast<duckdb::BoundFunctionExpression>();
  const auto &name= function.Function().GetName();
  if (is_other_regexp(context, function))
    return true;
  if (name == duckdb::Identifier("mariadb_date_format"))
    return !function.BindInfo();
  for (const char *other :
       {"||", "json_contains", "json_keys", "json_array", "json_object"})
    if (name == duckdb::Identifier(other))
      return true;
  /* A time of day in DuckDB: 23:59 + INTERVAL 2 MINUTE is 00:01 */
  for (const char *sum :
       {"+", "-", "duckdb_native_add", "duckdb_native_subtract"})
    if (name == duckdb::Identifier(sum) &&
        function.GetReturnType().id() == duckdb::LogicalTypeId::TIME)
      return true;
  if (name == duckdb::Identifier("-"))
    return function.GetReturnType().id() == duckdb::LogicalTypeId::INTERVAL &&
           function.GetChildren()[0]->GetReturnType().id() !=
               duckdb::LogicalTypeId::INTERVAL;
  if (duckdb::BoundCastExpression::IsCast(expression) &&
      function.GetReturnType().IsNumeric() &&
      function.GetChildren()[0]->GetReturnType().id() ==
          duckdb::LogicalTypeId::BLOB)
    return true;
  /* Bytes that DuckDB prints as '\\x00', see find_unsuitable_text() */
  if ((name == duckdb::Identifier("concat") ||
       name == duckdb::Identifier("concat_ws") ||
       (duckdb::BoundCastExpression::IsCast(expression) &&
        function.GetReturnType().id() == duckdb::LogicalTypeId::VARCHAR)) &&
      std::any_of(function.GetChildren().begin(), function.GetChildren().end(),
                  [](const auto &child) {
                    return child->GetReturnType().id() ==
                               duckdb::LogicalTypeId::BLOB &&
                           child->IsFoldable();
                  }))
    return true;
  /* By the bytes, not by the collation */
  if (name == duckdb::Identifier("greatest") ||
      name == duckdb::Identifier("least"))
    return function.GetReturnType().id() == duckdb::LogicalTypeId::VARCHAR;
  /* EXTRACT(MICROSECOND) has the seconds, too */
  if (name == duckdb::Identifier("date_part"))
    return function.GetChildren()[0]->ToString().find("microsecond") !=
           std::string::npos;
  /* INTERVAL 1.5 HOUR: DuckDB cuts the fraction off, MariaDB rounds */
  if (name == duckdb::Identifier("trunc"))
    return !is_integer_cast(*function.GetChildren()[0]);
  return false;
}

static bool loses_text_below(duckdb::ClientContext &context,
                             const duckdb::Expression &expression, TextUse use,
                             bool filter)
{
  bool found= loses_text(context, expression, use) ||
              compares_rows(context, expression, filter) ||
              is_not_the_same(context, expression);
  const TextUse arguments= use_of_arguments(expression);
  filter= filter && expression.GetExpressionType() ==
                        duckdb::ExpressionType::CONJUNCTION_AND;
  if (expression.GetExpressionClass() ==
      duckdb::ExpressionClass::BOUND_AGGREGATE)
  {
    /* AVG(date) is a date in DuckDB, a number in MariaDB */
    const auto &aggregate= expression.Cast<duckdb::BoundAggregateExpression>();
    found= found ||
           (aggregate.Function().GetName() == duckdb::Identifier("avg") &&
            aggregate.GetReturnType().IsTemporal());
  }
  duckdb::ExpressionIterator::EnumerateChildren(
      expression, [&](const duckdb::Expression &child) {
        found= found || loses_text_below(context, child, arguments, filter);
      });
  return found;
}

/*
  A recursive UNION of text, where the rewriter of the plan has no key to compare
  instead
*/
static bool counts_trailing_spaces(duckdb::LogicalOperator &plan)
{
  auto has_text= [](const duckdb::vector<duckdb::LogicalType> &types) {
    return std::any_of(types.begin(), types.end(),
                       [](const duckdb::LogicalType &type) {
                         return type.id() == duckdb::LogicalTypeId::VARCHAR;
                       });
  };
  switch (plan.type)
  {
  case duckdb::LogicalOperatorType::LOGICAL_RECURSIVE_CTE:
    return !plan.Cast<duckdb::LogicalRecursiveCTE>().union_all &&
           has_text(plan.types);
  default:
    return false;
  }
}

static bool loses_text(duckdb::ClientContext &context,
                       duckdb::LogicalOperator &plan)
{
  const bool filter= plan.type == duckdb::LogicalOperatorType::LOGICAL_FILTER;
  bool found= counts_trailing_spaces(plan);
  TextUse use= TextUse::OPERAND;
  if (plan.type == duckdb::LogicalOperatorType::LOGICAL_COMPARISON_JOIN ||
      plan.type == duckdb::LogicalOperatorType::LOGICAL_DELIM_JOIN)
  {
    use= TextUse::COMPARED;
    for (const auto &condition :
         plan.Cast<duckdb::LogicalComparisonJoin>().conditions)
      found|= condition.IsComparison() &&
              (condition.GetLHS().GetReturnType().IsNested() ||
               orders_numbers_as_text(condition.GetComparisonType(),
                                      condition.GetLHS(), condition.GetRHS()));
  }
  duckdb::LogicalOperatorVisitor::EnumerateExpressions(
      plan, [&](duckdb::unique_ptr<duckdb::Expression> *expression) {
        found= found ||
                loses_text_below(context, **expression, use, filter);
      });
  for (auto &child : plan.children)
    found= found || loses_text(context, *child);
  return found;
}

/* Text that a strict sql_mode does not let an INSERT ... SELECT convert */
static bool converts_text(const duckdb::Expression &expression)
{
  bool found= false;
  if (is_cast(expression))
  {
    const auto &cast= expression.Cast<duckdb::BoundFunctionExpression>();
    const auto &type= duckdb::BoundCastExpression::TargetType(cast);
    found|= duckdb::BoundCastExpression::SourceType(cast).id() ==
                duckdb::LogicalTypeId::VARCHAR &&
            (type.IsNumeric() ||
             type.id() == duckdb::LogicalTypeId::BOOLEAN) &&
            !duckdb::BoundCastExpression::Child(cast).IsFoldable();
  }
  duckdb::ExpressionIterator::EnumerateChildren(
      expression, [&](const duckdb::Expression &child) {
        found= found || converts_text(child);
      });
  return found;
}

/*
  Text that MariaDB would warn of when it takes it for a number. The rewriter of
  the plan compares text with a number as DOUBLE, and its function for that notes
  such texts itself.
*/
static bool converts_text_unnoted(duckdb::ClientContext &context,
                                  const duckdb::Expression &expression,
                                  bool is_compared= false)
{
  bool found= false;
  if (is_cast(expression))
  {
    const auto &cast= expression.Cast<duckdb::BoundFunctionExpression>();
    const auto &type= duckdb::BoundCastExpression::TargetType(cast);
    const auto &child= duckdb::BoundCastExpression::Child(cast);
    duckdb::Value text;
    if (duckdb::BoundCastExpression::SourceType(cast).id() ==
            duckdb::LogicalTypeId::VARCHAR &&
        (type.IsNumeric() || type.id() == duckdb::LogicalTypeId::BOOLEAN))
      found= child.IsFoldable()
                 ? !duckdb::ExpressionExecutor::TryEvaluateScalar(
                       context, child, text) ||
                       (!text.IsNull() && !is_number_text(text.ToString()))
                 : !is_compared;
  }
  const auto type= expression.GetExpressionType();
  const bool compares=
      duckdb::BoundComparisonExpression::IsComparison(expression) &&
      type != duckdb::ExpressionType::COMPARE_DISTINCT_FROM &&
      type != duckdb::ExpressionType::COMPARE_NOT_DISTINCT_FROM;
  duckdb::ExpressionIterator::EnumerateChildren(
      expression, [&](const duckdb::Expression &child) {
        found= found || converts_text_unnoted(context, child, compares);
      });
  return found;
}

static bool converts_text(duckdb::LogicalOperator &plan);

static bool converts_text_unnoted(duckdb::ClientContext &context,
                                  duckdb::LogicalOperator &plan)
{
  bool found= (plan.type == duckdb::LogicalOperatorType::LOGICAL_COMPARISON_JOIN ||
               plan.type == duckdb::LogicalOperatorType::LOGICAL_DELIM_JOIN) &&
              converts_text(plan);
  duckdb::LogicalOperatorVisitor::EnumerateExpressions(
      plan, [&](duckdb::unique_ptr<duckdb::Expression> *expression) {
        found= found || converts_text_unnoted(context, **expression);
      });
  for (auto &child : plan.children)
    found= found || converts_text_unnoted(context, *child);
  return found;
}

static bool converts_text(duckdb::LogicalOperator &plan)
{
  bool found= false;
  /* number IN (SELECT text) */
  if (plan.type == duckdb::LogicalOperatorType::LOGICAL_COMPARISON_JOIN ||
      plan.type == duckdb::LogicalOperatorType::LOGICAL_DELIM_JOIN)
    for (const auto &condition :
         plan.Cast<duckdb::LogicalComparisonJoin>().conditions)
      found|= condition.IsComparison() &&
              (number_as_text(condition.GetLHS()) ||
               number_as_text(condition.GetRHS()));
  duckdb::LogicalOperatorVisitor::EnumerateExpressions(
      plan, [&](duckdb::unique_ptr<duckdb::Expression> *expression) {
        found= found || converts_text(**expression);
      });
  for (auto &child : plan.children)
    found= found || converts_text(*child);
  return found;
}

static StatementChecks statement_checks(THD *thd, bool changes_rows)
{
  StatementChecks checks;
  checks.notes= changes_rows;
  checks.recursive_steps= thd->variables.max_recursive_iterations;
  checks.dates= thd->lex->sql_command == SQLCOM_INSERT_SELECT &&
                thd->is_strict_mode() && !thd->lex->ignore;
  /* DuckDB cannot undo a failed statement alone then, nor in a function */
  auto *ctx= get_thd_context(thd);
  checks.changed_before=
      thd->in_sub_stmt ||
      (thd->in_multi_stmt_transaction_mode() &&
       (ctx->has_buffered_rows() ||
        (ctx->has_transaction() && ctx->changes_data())));
  checks.division=
      (checks.dates || changes_rows) &&
      (thd->variables.sql_mode & MODE_ERROR_FOR_DIVISION_BY_ZERO);
  return checks;
}

void use_decimals(const duckdb::SQLStatement &statement,
                  const DecimalPlan &decimals)
{
  last_bound= {&statement, decimals};
}

bool duckdb_can_bind(THD *thd, const duckdb::SQLStatement &statement)
{
  try
  {
    auto &context=
        *get_thd_context(thd)->bind_connection(get_thd_schema(thd)).context;
    auto copy= statement.Copy();
    context.RunFunctionInTransaction(
        [&]() { duckdb::Binder::CreateBinder(context)->Bind(*copy); });
    return true;
  }
  catch (const std::exception &e)
  {
    log_error(duckdb::ErrorData(e).Message());
  }
  return false;
}

static bool finds_row(THD *thd, const std::vector<std::string> &queries)
{
  for (const auto &query : queries)
  {
    auto result= duckdb_query(get_thd_context(thd)->get_connection(), query);
    if (result->HasError())
      return true;
    const auto rows= result->Fetch();
    if (rows && rows->size())
      return true;
  }
  return false;
}

/*
  Finds out if DuckDB knows all functions and types of a query, on a
  connection of its own: a failure can abort the session's transaction.
  Parses the query if that is not done yet.
*/
bool duckdb_can_bind(THD *thd, const std::string &query,
                     duckdb::unique_ptr<duckdb::SQLStatement> &statement,
                     const StatementNames &names, const EnumColumns &enums,
                     size_t enum_sort_keys, std::string &error,
                     BoundQuery *changed_rows, bool has_external_tables)
{
  last_bound.statement= nullptr;
  try
  {
    const auto schema= get_thd_schema(thd);
    auto &connection= get_thd_context(thd)->bind_connection(schema);
    struct ParsedSelect : duckdb::ClientContextState
    {
      std::string text, schema;
      duckdb::unique_ptr<duckdb::SQLStatement> syntax, adapted;
      duckdb::unique_ptr<duckdb::LogicalOperator> plan;
      duckdb::StatementProperties properties;
    };
    duckdb::shared_ptr<ParsedSelect> last;
    if (!statement && !changed_rows && query.size() <= 4096)
    {
      last= connection.context->registered_state->GetOrCreate<ParsedSelect>(
          "mariadb_parsed_select");
      if (!last->syntax || last->text != query)
      {
        last->plan.reset();
        auto parsed= parse_mariadb_statement(connection, query);
        last->text= query;
        last->syntax= std::move(parsed);
      }
      statement= last->syntax->Copy();
    }
    if (!statement)
      statement= parse_mariadb_statement(connection, query);
    error= resolve_mariadb_names(statement->Cast<duckdb::SelectStatement>(),
                                 names);
    if (!error.empty())
      return false;
    error= adapt_mariadb_statement(
        statement->Cast<duckdb::SelectStatement>(),
        thd->variables.div_precincrement,
        thd->variables.optimizer_switch & OPTIMIZER_SWITCH_DERIVED_MERGE,
        thd->variables.sql_mode & MODE_PIPES_AS_CONCAT,
        names,
        thd->variables.group_concat_max_len < 1024 * 1024
            ? thd->variables.group_concat_max_len
            : 0);
    if (!error.empty())
      return false;
    error= check_mariadb_statement(statement->Cast<duckdb::SelectStatement>(),
                                   statement_checks(thd, changed_rows != nullptr));
    if (!error.empty())
      return false;
    if (has_external_tables || enum_sort_keys ||
        thd->lex->sql_command != SQLCOM_SELECT)
      last.reset();
    auto &context= *connection.context;
    std::vector<std::string> unsuitable;
    context.RunFunctionInTransaction([&]() {
      DecimalPlan initial;
      initial.checking_query= true;
      const UseDecimalPlan checking(initial);
      duckdb::BoundStatement bound;
      if (last && last->plan && last->schema == schema &&
          statement->Cast<duckdb::SelectStatement>().Equals(*last->adapted) &&
          std::all_of(last->properties.read_databases.begin(),
                      last->properties.read_databases.end(),
                      [&](const auto &db) {
                        return duckdb::CheckCatalogIdentity(context, db.first,
                                                           db.second);
                      }))
        bound.plan= std::move(last->plan);
      else
      {
        auto copy= statement->Copy();
        auto binder= duckdb::Binder::CreateBinder(context);
        bound= binder->Bind(*copy);
        bound.plan->ResolveOperatorTypes();
        const auto &properties= binder->GetStatementProperties();
        if (last && !properties.always_require_rebind &&
            properties.IsReadOnly() && properties.bound_all_parameters &&
            !properties.parameter_count && !properties.read_databases.empty())
        {
          last->plan.reset();
          last->adapted= statement->Copy();
          last->schema= schema;
          last->properties= properties;
        }
        else
          last.reset();
      }
      last_bound= {statement.get(), plan_decimals(context, *bound.plan)};
      /* The statistics do not have the rows of this transaction yet */
      auto *ctx= get_thd_context(thd);
      if (ctx->has_buffered_rows() ||
          (ctx->has_transaction() && ctx->changes_data()))
        last_bound.decimals.short_products= false;
      else
        last_bound.decimals.knows_rows= true;
      if (changed_rows)
        *changed_rows= {bound.types, last_bound.decimals};
      if (loses_text(context, *bound.plan) ||
          !find_unsuitable_text(*bound.plan, unsuitable) ||
          (!unsuitable.empty() && ctx->has_buffered_rows()))
        error= "a string or operator has another meaning in DuckDB";
      else if (changed_rows ? converts_text_unnoted(context, *bound.plan)
                            : thd->lex->sql_command == SQLCOM_INSERT_SELECT &&
                                  thd->is_strict_mode() && !thd->lex->ignore &&
                                  converts_text(*bound.plan))
        error= "a strict sql_mode may refuse the text";
      else if (enum_sort_keys || !enums.empty())
      {
        const EnumUse use= sort_enums_by_number(context, *bound.plan, enums);
        if (use.sort_keys != enum_sort_keys)
          error= "the query sorts by an ENUM or SET";
        else if (use.as_number)
          error= "the query uses the number of an ENUM or SET";
      }
      if (last && error.empty())
        last->plan= std::move(bound.plan);
    });
    if (error.empty() && finds_row(thd, unsuitable))
      error= "a text that DuckDB reads in another way";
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
