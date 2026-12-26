/*
  Copyright (c) 2026, MariaDB Foundation.
  Copyright (c) 2026, Roman Nozdrin <drrtuy@gmail.com>
  Copyright (c) 2026, Leonid Fedorov <leontodys@gmail.com>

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

#include "mariadb_statement.h"
#include "mariadb_checks.h"
#include "duckdb_mariadb_json.h"
#include "duckdb_mariadb_round.h"

#include "duckdb/parser/expression/case_expression.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/comparison_expression.hpp"
#include "duckdb/parser/expression/conjunction_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/operator_expression.hpp"
#include "duckdb/parser/expression/star_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/expression/window_expression.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/query_node/set_operation_node.hpp"
#include "duckdb/parser/result_modifier.hpp"
#include "duckdb/parser/query_node/delete_query_node.hpp"
#include "duckdb/parser/query_node/update_query_node.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/parser/statement/delete_statement.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/statement/update_statement.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"

#include <algorithm>
#include <cstdlib>
#include <string_view>
#include <functional>

namespace myduck
{

using duckdb::ExpressionClass;
using duckdb::FunctionExpression;
using duckdb::Identifier;
using duckdb::ParsedExpression;
using duckdb::ParsedExpressionIterator;
using ParsedPtr= duckdb::unique_ptr<ParsedExpression>;

namespace
{

class StatementAdapter
{
public:
  StatementAdapter(unsigned div_precision_increment, bool merges_derived,
                   bool pipes_as_concat, const StatementNames &names,
                   uint64_t concat_bytes)
      : m_increment(div_precision_increment), m_merges_derived(merges_derived),
        m_pipes_as_concat(pipes_as_concat),
        m_has_text_extremes(names.has_text_extremes),
        m_sums_only_texts(names.sums_only_texts),
        m_shows_dates_or_texts(names.shows_dates_or_texts),
        m_concat_bytes(concat_bytes)
  {
  }

  /* Why MariaDB has to run the statement, or an empty text */
  const std::string &refusal() const { return m_refusal; }

  void adapt(duckdb::QueryNode &node, bool in_subquery= false)
  {
    ParsedExpressionIterator::EnumerateQueryNodeChildren(
        node, [&](ParsedPtr &expression) { adapt(expression, in_subquery); },
        [&](duckdb::TableRef &table) {
          if (table.type == duckdb::TableReferenceType::SUBQUERY)
          {
            auto &derived= *table.Cast<duckdb::SubqueryRef>().subquery->node;
            check_json_columns(derived, false);
            adapt_table(derived);
          }
        });
    for (auto &cte : node.cte_map.map)
      if (cte.second->query_node)
      {
        check_json_columns(*cte.second->query_node, false);
        adapt_table(*cte.second->query_node);
      }
    check_json_columns(node, true);
    adapt_groups(node);
    adapt_limits(node);
  }

  /*
    A result: its numbers have the digits that they show. Those of a UNION
    depend on all its parts.
  */
  void adapt_result(duckdb::QueryNode &node, bool in_union= false)
  {
    if (node.type == duckdb::QueryNodeType::SET_OPERATION_NODE)
    {
      for (auto &child : node.Cast<duckdb::SetOperationNode>().children)
        adapt_result(*child, true);
      return;
    }
    if (node.type != duckdb::QueryNodeType::SELECT_NODE)
      return;
    auto &select= node.Cast<duckdb::SelectNode>();
    for (auto &expression : select.select_list)
    {
      const auto &groups= select.groups.group_expressions;
      if (std::any_of(groups.begin(), groups.end(), [&](const ParsedPtr &group) {
            return group->Equals(*expression);
          }))
        continue;
      auto exact= expression->Copy();
      if (!make_exact(exact, in_union))
        continue;
      ParsedExpressionIterator::EnumerateQueryNodeModifiers(
          select, [&](ParsedPtr &key) {
            if (key->Equals(*expression))
              key= exact->Copy();
          });
      if (!exact->HasAlias())
        exact->SetAlias(expression->GetName());
      expression= std::move(exact);
    }
  }

  void sort_rollup(duckdb::QueryNode &node)
  {
    if (node.type == duckdb::QueryNodeType::SELECT_NODE)
      sort_rollup(node.Cast<duckdb::SelectNode>());
  }

private:
  /* MariaDB stores a derived table like this, and merges the others */
  bool is_stored(const duckdb::QueryNode &node) const
  {
    if (node.type != duckdb::QueryNodeType::SELECT_NODE || !m_merges_derived)
      return true;
    /* ORDER BY without LIMIT has no meaning there */
    for (const auto &modifier : node.modifiers)
      if (modifier->type != duckdb::ResultModifierType::ORDER_MODIFIER)
        return true;
    const auto &select= node.Cast<duckdb::SelectNode>();
    return !select.groups.group_expressions.empty() || select.having ||
           !select.from_table ||
           select.from_table->type == duckdb::TableReferenceType::EMPTY_FROM ||
           std::any_of(select.select_list.begin(), select.select_list.end(),
                       [](const ParsedPtr &expression) {
                         return is_aggregate(*expression);
                       });
  }

  /* Or another function that keeps MariaDB from merging */
  static bool is_aggregate(const ParsedExpression &expression)
  {
    if (expression.GetExpressionClass() == ExpressionClass::WINDOW ||
        is_function(expression, {"rand", "random", "uuid"}) ||
        is_function(expression, {"sum", "count", "count_star", "min", "max",
                                 "group_concat", "string_agg",
                                 MARIADB_CONCAT_DISTINCT, "stddev",
                                 "variance", "std", "stddev_pop", "stddev_samp",
                                 "var_pop", "var_samp", "bit_and", "bit_or",
                                 "bit_xor"}))
      return true;
    bool found= false;
    ParsedExpressionIterator::EnumerateChildren(
        expression, [&](const ParsedExpression &child) {
          found= found || is_aggregate(child);
        });
    return found;
  }

  void adapt_table(duckdb::QueryNode &node)
  {
    adapt_groups(node);
    adapt_limits(node);
    if (is_stored(node))
      adapt_result(node);
    if (!node.modifiers.empty())
      sort_rollup(node);
  }

  /* 18446744073709551615 stands for all rows */
  static void adapt_limits(duckdb::QueryNode &node)
  {
    for (auto &modifier : node.modifiers)
    {
      if (modifier->type != duckdb::ResultModifierType::LIMIT_MODIFIER)
        continue;
      auto &limit= modifier->Cast<duckdb::LimitModifier>().limit;
      if (limit &&
          limit->GetExpressionClass() == ExpressionClass::CONSTANT &&
          std::strtoull(limit->ToString().c_str(), nullptr, 10) > INT64_MAX)
        limit.reset();
    }
  }

  static void replace(ParsedPtr &expression, const ParsedExpression &old,
                      const ParsedExpression &changed)
  {
    if (expression->Equals(old))
    {
      auto copy= changed.Copy();
      copy->SetAlias(expression->GetAlias());
      expression= std::move(copy);
      return;
    }
    ParsedExpressionIterator::EnumerateChildren(
        *expression,
        [&](ParsedPtr &child) { replace(child, old, changed); });
  }

  /* MariaDB groups by the digits that it shows */
  void adapt_groups(duckdb::QueryNode &node)
  {
    if (node.type == duckdb::QueryNodeType::SET_OPERATION_NODE)
      for (auto &child : node.Cast<duckdb::SetOperationNode>().children)
        adapt_groups(*child);
    if (node.type != duckdb::QueryNodeType::SELECT_NODE)
      return;
    auto &select= node.Cast<duckdb::SelectNode>();
    for (auto &group : select.groups.group_expressions)
    {
      auto exact= group->Copy();
      if (!make_exact(exact, false))
        continue;
      const ParsedPtr old= std::move(group);
      group= exact->Copy();
      for (auto &expression : select.select_list)
      {
        const bool is_named= expression->HasAlias();
        const auto name= expression->GetName();
        replace(expression, *old, *exact);
        if (!is_named)
          expression->SetAlias(name);
      }
      if (select.having)
        replace(select.having, *old, *exact);
      ParsedExpressionIterator::EnumerateQueryNodeModifiers(
          select, [&](ParsedPtr &key) { replace(key, *old, *exact); });
    }
  }

  static bool is_operator(const ParsedExpression &expression,
                          std::initializer_list<duckdb::ExpressionType> types)
  {
    return std::find(types.begin(), types.end(),
                     expression.GetExpressionType()) != types.end();
  }

  static bool is_function(const ParsedExpression &expression,
                          std::initializer_list<std::string_view> names)
  {
    if (expression.GetExpressionClass() != ExpressionClass::FUNCTION)
      return false;
    const auto &name=
        expression.Cast<FunctionExpression>().FunctionName().GetIdentifierName();
    return std::any_of(names.begin(), names.end(), [&](std::string_view other) {
      return duckdb::StringUtil::CIEquals(name.data(), name.size(),
                                           other.data(), other.size());
    });
  }

  /* Null if DuckDB counts in another way: Jan 31 to Feb 28 is a month there */
  static ParsedPtr difference_of_times(ParsedExpression &expression)
  {
    auto &arguments=
        expression.Cast<FunctionExpression>().GetArgumentsMutable();
    if (arguments.size() != 3)
      return nullptr;
    const auto unit= arguments[0].GetExpression().GetName();
    for (const char *known :
         {"microsecond", "second", "minute", "hour", "day", "week"})
    {
      if (unit != Identifier(known))
        continue;
      duckdb::vector<ParsedPtr> children;
      children.push_back(duckdb::ConstantExpression::String(known));
      for (size_t i= 1; i < 3; i++)
        children.push_back(duckdb::make_uniq<duckdb::CastExpression>(
            duckdb::LogicalType::TIMESTAMP,
            std::move(arguments[i].GetExpressionMutable())));
      return duckdb::make_uniq<FunctionExpression>(Identifier("datesub"),
                                                   std::move(children));
    }
    return nullptr;
  }

  static bool is_row(const ParsedExpression &expression)
  {
    return is_function(expression, {"row"}) &&
           expression.Cast<FunctionExpression>().GetArguments().size() > 1;
  }

  static const ParsedExpression &row_part(const ParsedExpression &row,
                                          size_t position)
  {
    return row.Cast<FunctionExpression>().GetArguments()[position]
        .GetExpression();
  }

  /*
    A column, a constant or a calculation with them can be written again without
    a new meaning
  */
  static bool is_plain(const ParsedExpression &expression)
  {
    if (is_function(expression, {"+", "-", "*"}))
    {
      const auto &arguments= expression.Cast<FunctionExpression>().GetArguments();
      return std::all_of(arguments.begin(), arguments.end(),
                         [](const auto &argument) {
                           return is_plain(argument.GetExpression());
                         });
    }
    return expression.GetExpressionClass() == ExpressionClass::COLUMN_REF ||
           expression.GetExpressionClass() == ExpressionClass::CONSTANT;
  }

  static ParsedPtr compare_parts(duckdb::ExpressionType type,
                                 const ParsedExpression &left,
                                 const ParsedExpression &right)
  {
    return duckdb::make_uniq<duckdb::ComparisonExpression>(
        type, left.Copy(), right.Copy());
  }

  static ParsedPtr join_parts(duckdb::ExpressionType type,
                              duckdb::vector<ParsedPtr> parts)
  {
    ParsedPtr result= std::move(parts[0]);
    for (size_t i= 1; i < parts.size(); i++)
      result= duckdb::make_uniq<duckdb::ConjunctionExpression>(
          type, std::move(result), std::move(parts[i]));
    return result;
  }

  /*
    (a, b) = (x, y) is a = x AND b = y, with the same result for NULL. DuckDB
    compares rows as a whole, with another result for NULL. The same holds for
    <>, IN, NOT IN and the order of rows, which MariaDB takes by the first
    column that differs. The parts are written more than once, so only columns
    and constants may stand in them.
  */
  static ParsedPtr split_rows(ParsedExpression &expression)
  {
    using duckdb::ExpressionType;
    if (expression.GetExpressionClass() == ExpressionClass::COMPARISON)
    {
      auto &comparison= expression.Cast<duckdb::ComparisonExpression>();
      const auto type= expression.GetExpressionType();
      if (!is_row(comparison.Left()) || !is_row(comparison.Right()))
        return nullptr;
      const size_t size=
          comparison.Left().Cast<FunctionExpression>().GetArguments().size();
      if (size != comparison.Right().Cast<FunctionExpression>()
                      .GetArguments().size())
        return nullptr;
      duckdb::vector<ParsedPtr> parts;
      if (type == ExpressionType::COMPARE_EQUAL ||
          type == ExpressionType::COMPARE_NOTEQUAL)
      {
        for (size_t i= 0; i < size; i++)
          parts.push_back(compare_parts(type, row_part(comparison.Left(), i),
                                        row_part(comparison.Right(), i)));
        return join_parts(type == ExpressionType::COMPARE_EQUAL
                              ? ExpressionType::CONJUNCTION_AND
                              : ExpressionType::CONJUNCTION_OR,
                          std::move(parts));
      }
      const bool less= type == ExpressionType::COMPARE_LESSTHAN ||
                       type == ExpressionType::COMPARE_LESSTHANOREQUALTO;
      if (!less && type != ExpressionType::COMPARE_GREATERTHAN &&
          type != ExpressionType::COMPARE_GREATERTHANOREQUALTO)
        return nullptr;
      for (size_t i= 0; i < size; i++)
        if (!is_plain(row_part(comparison.Left(), i)) ||
            !is_plain(row_part(comparison.Right(), i)))
          return nullptr;
      const auto strict= less ? ExpressionType::COMPARE_LESSTHAN
                              : ExpressionType::COMPARE_GREATERTHAN;
      ParsedPtr result= compare_parts(type, row_part(comparison.Left(), size - 1),
                                      row_part(comparison.Right(), size - 1));
      for (size_t i= size - 1; i-- > 0;)
      {
        duckdb::vector<ParsedPtr> same;
        same.push_back(compare_parts(ExpressionType::COMPARE_EQUAL,
                                     row_part(comparison.Left(), i),
                                     row_part(comparison.Right(), i)));
        same.push_back(std::move(result));
        duckdb::vector<ParsedPtr> either;
        either.push_back(compare_parts(strict, row_part(comparison.Left(), i),
                                       row_part(comparison.Right(), i)));
        either.push_back(
            join_parts(ExpressionType::CONJUNCTION_AND, std::move(same)));
        result= join_parts(ExpressionType::CONJUNCTION_OR, std::move(either));
      }
      return result;
    }
    if (expression.GetExpressionType() != ExpressionType::COMPARE_IN &&
        expression.GetExpressionType() != ExpressionType::COMPARE_NOT_IN)
      return nullptr;
    if (expression.GetExpressionClass() != ExpressionClass::OPERATOR)
      return nullptr;
    const bool negated=
        expression.GetExpressionType() == ExpressionType::COMPARE_NOT_IN;
    auto &children= expression.Cast<duckdb::OperatorExpression>().GetChildren();
    if (children.size() < 2 || !is_row(*children[0]))
      return nullptr;
    const auto &left= *children[0];
    const size_t size= left.Cast<FunctionExpression>().GetArguments().size();
    for (size_t i= 0; i < size; i++)
      if (!is_plain(row_part(left, i)))
        return nullptr;
    for (size_t k= 1; k < children.size(); k++)
      if (!is_row(*children[k]) ||
          children[k]->Cast<FunctionExpression>().GetArguments().size() !=
              size)
        return nullptr;
    /* MariaDB compares a column with all of them as one type */
    for (size_t i= 0; children.size() > 2 && i < size; i++)
    {
      auto kind= [&](size_t k) {
        const auto &part= row_part(*children[k], i);
        return part.GetExpressionClass() != ExpressionClass::CONSTANT ? 'x'
               : part.ToString()[0] == '\''                          ? 't'
                                                                     : 'n';
      };
      for (size_t k= 1; k < children.size(); k++)
        if (kind(k) == 'x' || kind(k) != kind(1))
          return nullptr;
    }
    duckdb::vector<ParsedPtr> alternatives;
    for (size_t k= 1; k < children.size(); k++)
    {
      duckdb::vector<ParsedPtr> parts;
      for (size_t i= 0; i < size; i++)
        parts.push_back(compare_parts(
            negated ? ExpressionType::COMPARE_NOTEQUAL
                    : ExpressionType::COMPARE_EQUAL,
            row_part(left, i), row_part(*children[k], i)));
      alternatives.push_back(join_parts(
          negated ? ExpressionType::CONJUNCTION_OR
                  : ExpressionType::CONJUNCTION_AND,
          std::move(parts)));
    }
    return join_parts(negated ? ExpressionType::CONJUNCTION_AND
                              : ExpressionType::CONJUNCTION_OR,
                      std::move(alternatives));
  }

  /* a <=> b is IS NOT DISTINCT FROM, which DuckDB reads as <=> of arrays */
  static ParsedPtr null_safe_equal(ParsedExpression &expression)
  {
    auto &arguments=
        expression.Cast<FunctionExpression>().GetArgumentsMutable();
    if (arguments.size() != 2)
      return nullptr;
    return duckdb::make_uniq<duckdb::ComparisonExpression>(
        duckdb::ExpressionType::COMPARE_NOT_DISTINCT_FROM,
        std::move(arguments[0].GetExpressionMutable()),
        std::move(arguments[1].GetExpressionMutable()));
  }

  /* With PIPES_AS_CONCAT, a || b is CONCAT(a, b), else it is OR */
  static ParsedPtr concatenation(ParsedExpression &expression)
  {
    auto &arguments=
        expression.Cast<FunctionExpression>().GetArgumentsMutable();
    if (arguments.size() != 2)
      return nullptr;
    duckdb::vector<ParsedPtr> parts;
    parts.push_back(std::move(arguments[0].GetExpressionMutable()));
    parts.push_back(std::move(arguments[1].GetExpressionMutable()));
    return duckdb::make_uniq<FunctionExpression>(Identifier("concat"),
                                                 std::move(parts));
  }

  ParsedPtr quotient(ParsedPtr dividend, ParsedPtr divisor) const
  {
    duckdb::vector<ParsedPtr> arguments;
    arguments.push_back(std::move(dividend));
    arguments.push_back(std::move(divisor));
    arguments.push_back(duckdb::ConstantExpression::FromValue(
        duckdb::Value::INTEGER((int32_t) m_increment)));
    return duckdb::make_uniq<FunctionExpression>(Identifier(MARIADB_QUOTIENT),
                                                 std::move(arguments));
  }

  /*
    JSON_EXTRACT(doc, '$.a') = 'x' finds "x", too. In other comparisons what it
    means depends on the type of the other operand.
  */
  void compare_json(ParsedExpression &expression)
  {
    bool numbers= true, texts= true;
    std::vector<ParsedPtr *> json;
    ParsedExpressionIterator::EnumerateChildren(
        expression, [&](ParsedPtr &child) {
          if (is_function(*child, {MARIADB_JSON_EXTRACT}))
          {
            json.push_back(&child);
            return;
          }
          const bool constant=
              child->GetExpressionClass() == ExpressionClass::CONSTANT;
          const std::string value= constant ? child->ToString() : "";
          const bool text= constant && value[0] == '\'';
          /* A longer integer is not exact as a DOUBLE */
          numbers&= constant && !text && value.size() <= 15;
          texts&= text;
        });
    if (json.empty() || takes_json_as_text(expression))
      return;
    if (expression.GetExpressionClass() == ExpressionClass::COMPARISON &&
        json.size() == 1 && numbers != texts)
      (*json[0])->Cast<FunctionExpression>().SetFunctionName(
          texts ? MARIADB_JSON_TEXT : MARIADB_JSON_NUMBER);
    else
      m_refusal= "JSON_EXTRACT() as an operand";
  }

  static bool takes_json_as_text(const ParsedExpression &expression)
  {
    return is_function(expression,
                       {"json_unquote", "concat", "concat_ws", "length",
                        "octet_length", "char_length", "character_length",
                        "lower", "upper", "lcase", "ucase", "left", "right",
                        "substr", "substring", "replace", "trim", "ifnull",
                        "coalesce", "min", "max", "count", MARIADB_LOWER,
                        MARIADB_UPPER, MARIADB_JSON_VALUE, MARIADB_JSON_EXTRACT,
                        MARIADB_JSON_EXISTS}) ||
           is_operator(expression,
                       {duckdb::ExpressionType::OPERATOR_IS_NULL,
                        duckdb::ExpressionType::OPERATOR_IS_NOT_NULL,
                        duckdb::ExpressionType::OPERATOR_COALESCE});
  }

  /* CASE JSON_EXTRACT() WHEN ... compares with a type of its own */
  void check_json_case(const ParsedExpression &expression)
  {
    if (expression.GetExpressionClass() != ExpressionClass::CASE)
      return;
    const auto &checks= expression.Cast<duckdb::CaseExpression>().CaseChecks();
    size_t comparisons= 0;
    for (const auto &check : checks)
      ParsedExpressionIterator::EnumerateChildren(
          *check.when_expr, [&](const ParsedExpression &child) {
            comparisons+=
                is_function(child, {MARIADB_JSON_TEXT, MARIADB_JSON_NUMBER});
          });
    if (comparisons > 1)
      m_refusal= "CASE with JSON_EXTRACT()";
  }

  /* WHERE takes true and "1" as true. A column hides that it is JSON. */
  void check_json_columns(duckdb::QueryNode &node, bool is_result)
  {
    if (node.type != duckdb::QueryNodeType::SELECT_NODE)
      return;
    const auto &select= node.Cast<duckdb::SelectNode>();
    auto is_json= [](const ParsedPtr &expression) {
      return expression && is_function(*expression, {MARIADB_JSON_EXTRACT});
    };
    if (is_json(select.where_clause) || is_json(select.having) ||
        (!is_result && std::any_of(select.select_list.begin(),
                                   select.select_list.end(), is_json)))
      m_refusal= "JSON_EXTRACT() as an operand";
  }

  /*
    DuckDB copies the first argument of NULLIF(), so a chain of them would double
    it each time: one CASE compares it with all the others
  */
  static void flatten_nullif(ParsedPtr &expression)
  {
    std::vector<ParsedPtr> others;
    ParsedPtr *value= &expression;
    while (is_function(**value, {"nullif"}))
    {
      auto &arguments=
          (*value)->Cast<FunctionExpression>().GetArgumentsMutable();
      if (arguments.size() != 2)
        return;
      others.push_back(arguments[1].GetExpression().Copy());
      value= &arguments[0].GetExpressionMutable();
    }
    if (others.size() < 2)
      return;
    auto choice= duckdb::make_uniq<duckdb::CaseExpression>();
    for (auto other= others.rbegin(); other != others.rend(); other++)
    {
      duckdb::CaseCheck check;
      check.when_expr= duckdb::make_uniq<duckdb::ComparisonExpression>(
          duckdb::ExpressionType::COMPARE_EQUAL, (*value)->Copy(),
          std::move(*other));
      check.then_expr= duckdb::ConstantExpression::Null();
      choice->CaseChecksMutable().push_back(std::move(check));
    }
    choice->ElseMutable()= (*value)->Copy();
    choice->SetAlias(expression->GetAlias());
    choice->SetQueryLocation(expression->GetQueryLocation());
    expression= std::move(choice);
  }

  /*
    GREATEST(a, b, ...): NULL if one is NULL, else the first one that no later
    one exceeds
  */
  static void compare_texts(ParsedPtr &expression)
  {
    const auto type= is_function(*expression, {"greatest"})
                         ? duckdb::ExpressionType::COMPARE_GREATERTHANOREQUALTO
                         : duckdb::ExpressionType::COMPARE_LESSTHANOREQUALTO;
    std::vector<ParsedPtr> values;
    for (const auto &argument :
         expression->Cast<FunctionExpression>().GetArguments())
      values.push_back(argument.GetExpression().Copy());
    if (values.size() < 2)
      return;
    auto choice= duckdb::make_uniq<duckdb::CaseExpression>();
    auto add= [&](ParsedPtr when, ParsedPtr then) {
      duckdb::CaseCheck check;
      check.when_expr= std::move(when);
      check.then_expr= std::move(then);
      choice->CaseChecksMutable().push_back(std::move(check));
    };
    for (const auto &value : values)
      add(duckdb::make_uniq<duckdb::OperatorExpression>(
              duckdb::ExpressionType::OPERATOR_IS_NULL, value->Copy()),
          duckdb::ConstantExpression::Null());
    for (size_t i= 0; i + 1 < values.size(); i++)
    {
      duckdb::vector<ParsedPtr> parts;
      for (size_t k= i + 1; k < values.size(); k++)
        parts.push_back(duckdb::make_uniq<duckdb::ComparisonExpression>(
            type, values[i]->Copy(), values[k]->Copy()));
      add(join_parts(duckdb::ExpressionType::CONJUNCTION_AND, std::move(parts)),
          values[i]->Copy());
    }
    choice->ElseMutable()= std::move(values.back());
    choice->SetAlias(expression->GetAlias());
    choice->SetQueryLocation(expression->GetQueryLocation());
    expression= std::move(choice);
  }

  /* NULL for what is no hexadecimal number or no cosine, not an error */
  static void allow_errors(ParsedPtr &expression)
  {
    auto attempt= duckdb::make_uniq<duckdb::OperatorExpression>(
        duckdb::ExpressionType::OPERATOR_TRY, expression->Copy());
    attempt->SetAlias(expression->GetAlias());
    attempt->SetQueryLocation(expression->GetQueryLocation());
    expression= std::move(attempt);
  }

  static bool may_escape(const ParsedExpression &pattern)
  {
    bool found= pattern.GetExpressionClass() == ExpressionClass::CONSTANT &&
                pattern.ToString().find('\\') != std::string::npos;
    ParsedExpressionIterator::EnumerateChildren(
        pattern, [&](const ParsedExpression &child) {
          found= found || may_escape(child);
        });
    return found;
  }

  /* LIKE '10\%': the backslash is an escape character in every sql_mode */
  void escape_pattern(ParsedPtr &expression)
  {
    auto &arguments=
        expression->Cast<FunctionExpression>().GetArgumentsMutable();
    if (arguments.size() != 2 || !may_escape(arguments[1].GetExpression()))
      return;
    /* DuckDB has an error for a pattern that ends with an escape character */
    const std::string text= arguments[1].GetExpression().ToString();
    const size_t end= text.size() < 2 ? 0 : text.size() - 1;
    size_t backslashes= 0;
    while (backslashes < end && text[end - 1 - backslashes] == '\\')
      backslashes++;
    if (arguments[1].GetExpression().GetExpressionClass() !=
            ExpressionClass::CONSTANT ||
        backslashes % 2)
      m_refusal= "a pattern that may end with a backslash";
    duckdb::vector<ParsedPtr> children;
    for (auto &argument : arguments)
      children.push_back(std::move(argument.GetExpressionMutable()));
    children.push_back(duckdb::ConstantExpression::String("\\"));
    auto like= duckdb::make_uniq<FunctionExpression>(
        Identifier(is_function(*expression, {"~~"}) ? "like_escape"
                                                    : "not_like_escape"),
        std::move(children));
    like->SetAlias(expression->GetAlias());
    like->SetQueryLocation(expression->GetQueryLocation());
    expression= std::move(like);
  }

  /*
    MariaDB's \d, \w, \s and [:digit:] take the digits, letters and spaces of all
    alphabets, those of DuckDB only ASCII. What is not known here stays, and
    MariaDB runs the query then.
  */
  static std::string translate_pattern(const std::string &pattern)
  {
    static const char DIGITS[]= "\\p{Nd}", LETTERS[]= "\\p{L}",
                      WORD[]= "\\p{L}\\p{N}\\p{Mn}\\p{Pc}",
                      SPACES[]= "\\t-\\r \\x{85}\\p{Z}";
    static const std::pair<const char *, const char *> CLASSES[]= {
        {"[:digit:]", DIGITS},
        {"[:alpha:]", LETTERS},
        {"[:alnum:]", "\\p{L}\\p{N}"},
        {"[:punct:]", "\\p{P}$+<=>^`|~"},
        {"[:xdigit:]", "0-9A-Fa-f"},
        {"[:cntrl:]", "\\p{Cc}"},
        {"[:blank:]", "\\t\\p{Zs}"},
        {"[:space:]", SPACES}};
    std::string changed;
    bool in_class= false;
    for (size_t i= 0; i < pattern.size(); i++)
    {
      /* Also a search without case makes a difference here */
      if (!in_class && (!pattern.compare(i, 11, "[[:upper:]]") ||
                        !pattern.compare(i, 11, "[[:lower:]]")))
      {
        changed+= pattern[i + 3] == 'u' ? "(?-i:\\p{Lu})" : "(?-i:\\p{Ll})";
        i+= 10;
        continue;
      }
      if (pattern[i] == '\\' && i + 1 < pattern.size())
      {
        const char letter= pattern[++i];
        const char *members= tolower(letter) == 'd'   ? DIGITS
                             : tolower(letter) == 'w' ? WORD
                             : tolower(letter) == 's' ? SPACES
                                                      : nullptr;
        const bool negated= isupper((unsigned char) letter);
        if (!members || (in_class && negated))
          changed+= pattern.substr(i - 1, 2);
        else if (in_class)
          changed+= members;
        else
          changed+= std::string(negated ? "[^" : "[") + members + "]";
        continue;
      }
      if (!in_class)
      {
        changed+= pattern[i];
        if ((in_class= pattern[i] == '['))
        {
          if (i + 1 < pattern.size() && pattern[i + 1] == '^')
            changed+= pattern[++i];
          if (i + 1 < pattern.size() && pattern[i + 1] == ']')
          {
            changed+= "\\]";
            i++;
          }
        }
        continue;
      }
      bool known= false;
      for (const auto &[name, members] : CLASSES)
        if (!pattern.compare(i, strlen(name), name))
        {
          changed+= members;
          i+= strlen(name) - 1;
          known= true;
          break;
        }
      if (known)
        continue;
      if (!pattern.compare(i, 2, "[:"))
        return pattern;
      in_class= pattern[i] != ']';
      changed+= pattern[i];
    }
    return changed;
  }

  static void adapt_regexp(ParsedExpression &expression)
  {
    auto &arguments=
        expression.Cast<FunctionExpression>().GetArgumentsMutable();
    if (arguments.size() < 2 || arguments[1].GetExpression().GetExpressionClass() !=
                                    ExpressionClass::CONSTANT)
      return;
    const std::string text= arguments[1].GetExpression().ToString();
    if (text.size() < 2 || text.front() != '\'' || text.back() != '\'')
      return;
    const std::string pattern= duckdb::StringUtil::Replace(
        text.substr(1, text.size() - 2), "''", "'");
    const std::string changed= translate_pattern(pattern);
    if (changed != pattern)
      arguments[1].GetExpressionMutable()=
          duckdb::ConstantExpression::String(changed);
  }

  /* Each comparison takes the type of its own constant, see compare_json() */
  static void split_json_list(ParsedPtr &expression)
  {
    static const size_t LONGEST= 50;
    using duckdb::ExpressionType;
    const auto type= expression->GetExpressionType();
    if (expression->GetExpressionClass() != ExpressionClass::OPERATOR ||
        (type != ExpressionType::COMPARE_IN &&
         type != ExpressionType::COMPARE_NOT_IN))
      return;
    const auto &children=
        expression->Cast<duckdb::OperatorExpression>().GetChildren();
    if (!is_function(*children[0], {"json_extract"}) ||
        children.size() > LONGEST)
      return;
    const bool negated= type == ExpressionType::COMPARE_NOT_IN;
    duckdb::vector<ParsedPtr> parts;
    for (size_t i= 1; i < children.size(); i++)
      if (children[i]->GetExpressionClass() != ExpressionClass::CONSTANT ||
          children[i]->ToString()[0] == '\'')
        return;
    for (size_t i= 1; i < children.size(); i++)
      parts.push_back(compare_parts(negated ? ExpressionType::COMPARE_NOTEQUAL
                                            : ExpressionType::COMPARE_EQUAL,
                                    *children[0], *children[i]));
    auto result= join_parts(negated ? ExpressionType::CONJUNCTION_AND
                                    : ExpressionType::CONJUNCTION_OR,
                            std::move(parts));
    result->SetAlias(expression->GetAlias());
    result->SetQueryLocation(expression->GetQueryLocation());
    expression= std::move(result);
  }

  /* CAST(text AS BINARY): DuckDB takes only ASCII there, and \x41 as one byte */
  static void use_bytes(ParsedPtr &expression)
  {
    if (expression->GetExpressionClass() != ExpressionClass::CAST)
      return;
    const auto type=
        expression->Cast<duckdb::CastExpression>().TargetType().ToString();
    if (!duckdb::StringUtil::CIEquals(type, "BLOB") &&
        !duckdb::StringUtil::CIEquals(type, "BINARY"))
      return;
    duckdb::vector<ParsedPtr> children;
    children.push_back(
        expression->Cast<duckdb::CastExpression>().Child().Copy());
    auto bytes= duckdb::make_uniq<FunctionExpression>(
        Identifier(MARIADB_BYTES), std::move(children));
    bytes->SetAlias(expression->GetAlias());
    bytes->SetQueryLocation(expression->GetQueryLocation());
    expression= std::move(bytes);
  }

  static ParsedPtr as_text(ParsedPtr value)
  {
    return duckdb::make_uniq<duckdb::CastExpression>(
        duckdb::LogicalType::VARCHAR, std::move(value));
  }

  /* IFNULL(date, ''): DuckDB would make a date of the text */
  static void choose_texts(ParsedExpression &expression)
  {
    std::vector<ParsedPtr *> results;
    if (is_function(expression, {"ifnull", "coalesce", "if"}))
      for (auto &argument :
           expression.Cast<FunctionExpression>().GetArgumentsMutable())
        results.push_back(&argument.GetExpressionMutable());
    else if (expression.GetExpressionType() ==
             duckdb::ExpressionType::OPERATOR_COALESCE)
      for (auto &child :
           expression.Cast<duckdb::OperatorExpression>().GetChildrenMutable())
        results.push_back(&child);
    if (is_function(expression, {"if"}))
      results.erase(results.begin());
    const bool has_text=
        std::any_of(results.begin(), results.end(), [](const ParsedPtr *value) {
          return (*value)->GetExpressionClass() == ExpressionClass::CONSTANT &&
                 (*value)->ToString()[0] == '\'';
        });
    if (has_text)
      for (auto *value : results)
        *value= as_text(std::move(*value));
  }

  static void add_texts(ParsedPtr &expression)
  {
    if (!is_function(*expression, {"sum", "avg"}))
      return;
    auto &argument= expression->Cast<FunctionExpression>()
                        .GetArgumentsMutable()[0]
                        .GetExpressionMutable();
    duckdb::vector<ParsedPtr> children;
    children.push_back(as_text(std::move(argument)));
    argument= duckdb::make_uniq<FunctionExpression>(
        Identifier("mariadb_text_to_double"), std::move(children));
  }

  void adapt(ParsedPtr &expression, bool in_subquery)
  {
    split_json_list(expression);
    if (is_function(*expression, {"regexp_matches", "regexp_replace",
                                  "regexp_instr", "regexp_substr"}))
      adapt_regexp(*expression);
    flatten_nullif(expression);
    if (m_has_text_extremes && is_function(*expression, {"greatest", "least"}))
      compare_texts(expression);
    if (is_function(*expression, {"~~", "!~~"}))
      escape_pattern(expression);
    ParsedExpressionIterator::EnumerateChildren(
        *expression, [&](ParsedPtr &child) { adapt(child, in_subquery); });
    use_bytes(expression);
    if (m_shows_dates_or_texts)
      choose_texts(*expression);
    if (m_sums_only_texts)
      add_texts(expression);
    if (is_function(*expression, {"unhex", "acos", "asin"}))
      allow_errors(expression);
    if (expression->GetExpressionClass() == ExpressionClass::SUBQUERY)
    {
      auto &node= *expression->Cast<duckdb::SubqueryExpression>()
                       .SubqueryMutable()
                       ->node;
      adapt(node, true);
      check_json_columns(node, false);
    }
    if (expression->GetExpressionClass() == ExpressionClass::WINDOW)
    {
      auto &window= expression->Cast<duckdb::WindowExpression>();
      for (auto &key : window.PartitionsMutable())
        if (!is_aggregate(*key))
          make_exact(key, false);
      for (auto &order : window.OrderByMutable())
        if (!is_aggregate(*order.expression))
          make_exact(order.expression, false);
    }
    if (is_function(*expression,
                    {"concat", "concat_ws", "length", "octet_length",
                     "char_length", "character_length", "lower", "lcase",
                     "upper", "ucase", "left", "right", "substr", "substring",
                     "mid", "replace", "trim", "ltrim", "rtrim", "lpad", "rpad",
                     "reverse", "repeat", "string_agg", "group_concat",
                     MARIADB_CONCAT_DISTINCT, "hex",
                     "md5", "locate", "instr", "substring_index"}))
      ParsedExpressionIterator::EnumerateChildren(
          *expression, [&](ParsedPtr &child) { print_local_time(child); });
    else if (is_function(*expression, {"+", "-", "date_add", "date_sub",
                                       "adddate", "subdate"}))
      add_to_local_time(*expression);
    ParsedPtr replacement= split_rows(*expression);
    if (m_concat_bytes &&
        is_function(*expression,
                    {"group_concat", "string_agg", MARIADB_CONCAT_DISTINCT}))
    {
      duckdb::vector<ParsedPtr> children;
      children.push_back(expression->Copy());
      children.push_back(duckdb::ConstantExpression::FromValue(
          duckdb::Value::UBIGINT(m_concat_bytes)));
      replacement= duckdb::make_uniq<FunctionExpression>(
          Identifier(MARIADB_CUT), std::move(children));
    }
    else if (!replacement &&
        is_function(*expression, {"lower", "lcase", "upper", "ucase"}))
      expression->Cast<FunctionExpression>().SetFunctionName(
          is_function(*expression, {"lower", "lcase"}) ? MARIADB_LOWER
                                                       : MARIADB_UPPER);
    else if (is_function(*expression, {"<=>"}))
      replacement= null_safe_equal(*expression);
    else if (m_pipes_as_concat && is_function(*expression, {"||"}))
      replacement= concatenation(*expression);
    else if (is_function(*expression, {"from_base64"}))
      expression->Cast<FunctionExpression>().SetFunctionName(
          MARIADB_FROM_BASE64);
    else if (is_function(*expression, {"json_value"}))
      expression->Cast<FunctionExpression>().SetFunctionName(
          MARIADB_JSON_VALUE);
    else if (is_function(*expression, {"json_extract"}))
      expression->Cast<FunctionExpression>().SetFunctionName(
          MARIADB_JSON_EXTRACT);
    else if (is_function(*expression, {"json_exists"}))
      expression->Cast<FunctionExpression>().SetFunctionName(
          MARIADB_JSON_EXISTS);
    else if (is_function(*expression, {"truncate"}) &&
             !has_quotient(*expression))
      expression->Cast<FunctionExpression>().SetFunctionName(MARIADB_TRUNCATE);
    else if (is_function(*expression, {"timestampdiff"}))
      replacement= difference_of_times(*expression);
    else if (is_function(*expression, {"/"}))
    {
      auto &arguments=
          expression->Cast<FunctionExpression>().GetArgumentsMutable();
      if (arguments.size() == 2)
        replacement= quotient(std::move(arguments[0].GetExpressionMutable()),
                              std::move(arguments[1].GetExpressionMutable()));
    }
    else if (is_function(*expression, {"avg"}))
    {
      auto sum= expression->Copy(), count= expression->Copy();
      sum->Cast<FunctionExpression>().SetFunctionName("sum");
      auto &denominator= count->Cast<FunctionExpression>();
      auto &arguments= denominator.GetArgumentsMutable();
      if (in_subquery && !denominator.Distinct() && arguments.size() == 1 &&
          arguments[0].GetExpression().GetExpressionClass() ==
              ExpressionClass::COLUMN_REF)
      {
        denominator.SetFunctionName("sum");
        auto &argument= arguments[0].GetExpressionMutable();
        argument= duckdb::make_uniq<duckdb::OperatorExpression>(
            duckdb::ExpressionType::OPERATOR_IS_NOT_NULL, std::move(argument));
      }
      else
        denominator.SetFunctionName("count");
      replacement= quotient(std::move(sum), std::move(count));
    }
    else if (expression->GetExpressionClass() == ExpressionClass::WINDOW &&
             expression->Cast<duckdb::WindowExpression>().FunctionName() ==
                 Identifier("avg"))
    {
      auto sum= expression->Copy(), count= expression->Copy();
      sum->Cast<duckdb::WindowExpression>().SetFunctionName("sum");
      count->Cast<duckdb::WindowExpression>().SetFunctionName("count");
      replacement= quotient(std::move(sum), std::move(count));
    }
    else if (is_function(*expression, {"count"}) &&
             expression->Cast<FunctionExpression>().Distinct())
      ParsedExpressionIterator::EnumerateChildren(
          *expression,
          [&](ParsedPtr &child) { make_exact(child, false); });
    else if (is_function(*expression, {"round"}))
      keep_zeros(*expression);
    if (!replacement)
    {
      compare_json(*expression);
      check_json_case(*expression);
      if (expression->GetExpressionClass() == ExpressionClass::WINDOW &&
          expression->Cast<duckdb::WindowExpression>().FunctionName() ==
              Identifier("median"))
        /* It has more digits than its argument */
        for (auto &argument :
             expression->Cast<duckdb::WindowExpression>().GetArgumentsMutable())
          argument.GetExpressionMutable()=
              duckdb::make_uniq<duckdb::CastExpression>(
                  duckdb::LogicalType::DOUBLE,
                  std::move(argument.GetExpressionMutable()));
      return;
    }
    replacement->SetAlias(expression->GetAlias());
    replacement->SetQueryLocation(expression->GetQueryLocation());
    expression= std::move(replacement);
  }

  /* DuckDB makes the text of NOW() with its time zone while it binds */
  static void print_local_time(ParsedPtr &expression)
  {
    if (is_function(*expression,
                    {"now", "get_current_timestamp", "current_timestamp",
                     "localtime", "localtimestamp", "sysdate"}))
      expression= duckdb::make_uniq<duckdb::CastExpression>(
          duckdb::LogicalType::TIMESTAMP, std::move(expression));
  }

  /* INTERVAL and not TO_DAYS(date) */
  static bool is_interval_of_number(const ParsedExpression &expression)
  {
    if (!is_function(expression,
                     {"to_years", "to_quarters", "to_months", "to_weeks",
                      "to_days", "to_hours", "to_minutes", "to_seconds",
                      "to_milliseconds", "to_microseconds"}))
      return false;
    const auto &arguments=
        expression.Cast<FunctionExpression>().GetArguments();
    if (arguments.size() != 1)
      return false;
    const auto &amount= arguments[0].GetExpression();
    if (amount.GetExpressionClass() == ExpressionClass::CAST)
    {
      const std::string type=
          amount.Cast<duckdb::CastExpression>().TargetType().ToString();
      return type == "INTEGER" || type == "BIGINT" || type == "DOUBLE";
    }
    return amount.GetExpressionClass() == ExpressionClass::CONSTANT &&
           amount.ToString().find('\'') == std::string::npos;
  }

  /*
    A TIMESTAMP and an INTERVAL is a local time in MariaDB, which does not care
    whether the clocks were changed between them, nor whether there is such a
    time at all.
  */
  static void add_to_local_time(ParsedExpression &sum)
  {
    auto &arguments= sum.Cast<FunctionExpression>().GetArgumentsMutable();
    if (arguments.size() != 2)
      return;
    for (size_t i= 0; i < 2; i++)
      if (is_interval_of_number(arguments[1 - i].GetExpression()))
      {
        auto &time= arguments[i].GetExpressionMutable();
        duckdb::vector<ParsedPtr> children;
        children.push_back(std::move(time));
        time= duckdb::make_uniq<FunctionExpression>(
            Identifier(MARIADB_LOCAL_TIME), std::move(children));
        return;
      }
  }

  /* ROUND(1.50, 4) is 1.5000, also as a part of another calculation */
  static void keep_zeros(ParsedExpression &round)
  {
    auto &arguments= round.Cast<FunctionExpression>().GetArgumentsMutable();
    if (arguments.size() != 2 ||
        arguments[1].GetExpression().GetExpressionClass() !=
            ExpressionClass::CONSTANT ||
        is_function(arguments[0].GetExpression(), {MARIADB_QUOTIENT}))
      return;
    duckdb::vector<ParsedPtr> children;
    children.push_back(std::move(arguments[0].GetExpressionMutable()));
    children.push_back(arguments[1].GetExpression().Copy());
    arguments[0].GetExpressionMutable()=
        duckdb::make_uniq<FunctionExpression>(Identifier(MARIADB_WITH_SCALE),
                                              std::move(children));
  }

  static void set_name(ParsedExpression &quotient, const char *name)
  {
    auto &function= quotient.Cast<FunctionExpression>();
    function.SetFunctionName(name);
    /* a / b / c: the first quotient has more digits than it shows */
    auto &dividend= function.GetArgumentsMutable()[0].GetExpressionMutable();
    if (is_function(*dividend, {MARIADB_QUOTIENT}))
      set_name(*dividend, MARIADB_FULL_QUOTIENT);
  }

  /* IFNULL(a / b, 0) shows the digits of a / b */
  bool shows_one_quotient(const ParsedExpression &expression) const
  {
    size_t quotients= 0, others= 0;
    auto count= [&](const ParsedExpression &value) {
      if (is_function(value, {MARIADB_QUOTIENT}))
        quotients++;
      else if (value.GetExpressionClass() != ExpressionClass::CONSTANT)
        others++;
      else
      {
        const std::string text= value.ToString();
        const size_t point= text.find('.');
        others+= point != std::string::npos &&
                 text.size() - point - 1 > m_increment;
      }
    };
    if (expression.GetExpressionClass() == ExpressionClass::CASE)
    {
      const auto &choice= expression.Cast<duckdb::CaseExpression>();
      for (const auto &check : choice.CaseChecks())
        count(*check.then_expr);
      count(choice.Else());
    }
    else if (is_function(expression, {"if"}))
    {
      const auto &arguments=
          expression.Cast<FunctionExpression>().GetArguments();
      for (size_t i= 1; i < arguments.size(); i++)
        count(arguments[i].GetExpression());
    }
    else
      ParsedExpressionIterator::EnumerateChildren(expression, count);
    return quotients == 1 && !others;
  }

  bool chooses_quotients(const ParsedExpression &expression) const
  {
    return (is_function(expression, {"if", "ifnull", "coalesce"}) ||
            expression.GetExpressionType() ==
                duckdb::ExpressionType::OPERATOR_COALESCE ||
            expression.GetExpressionClass() == ExpressionClass::CASE) &&
           has_quotient(expression) && !shows_one_quotient(expression);
  }

  static bool has_quotient(const ParsedExpression &expression)
  {
    bool found= is_function(expression, {MARIADB_QUOTIENT});
    ParsedExpressionIterator::EnumerateChildren(
        expression, [&](const ParsedExpression &child) {
          found= found || has_quotient(child);
        });
    return found;
  }

  /* With all digits, if what the expression shows depends on others, too */
  bool make_exact(ParsedPtr &pointer, bool full)
  {
    if (!full && ((is_function(*pointer, {"+", "-", "*", "%", "abs", "greatest",
                                        "least", "sum"}) &&
                   has_quotient(*pointer)) ||
                  chooses_quotients(*pointer)))
    {
      const auto alias= pointer->GetAlias();
      duckdb::vector<ParsedPtr> arguments;
      arguments.push_back(std::move(pointer));
      pointer= duckdb::make_uniq<FunctionExpression>(Identifier(MARIADB_SHOWN),
                                                     std::move(arguments));
      pointer->SetAlias(alias);
      return true;
    }
    ParsedExpression &expression= *pointer;
    if (is_function(expression, {MARIADB_QUOTIENT}))
    {
      set_name(expression,
               full ? MARIADB_FULL_QUOTIENT : MARIADB_EXACT_QUOTIENT);
      return true;
    }
    bool changed= false;
    const bool all_digits= full || !shows_one_quotient(expression);
    auto make_all_exact= [&](ParsedPtr &child) {
      changed|= make_exact(child, all_digits);
    };
    if (is_function(expression, {"ifnull", "coalesce", "nullif", "min", "max"}) ||
        expression.GetExpressionType() ==
            duckdb::ExpressionType::OPERATOR_COALESCE)
    {
      ParsedExpressionIterator::EnumerateChildren(expression, make_all_exact);
      return changed;
    }
    if (expression.GetExpressionClass() == ExpressionClass::CASE)
    {
      auto &choice= expression.Cast<duckdb::CaseExpression>();
      for (auto &check : choice.CaseChecksMutable())
        make_all_exact(check.then_expr);
      if (choice.ElseMutable())
        make_all_exact(choice.ElseMutable());
      return changed;
    }
    if (is_function(expression, {"if"}))
    {
      auto &arguments=
          expression.Cast<FunctionExpression>().GetArgumentsMutable();
      for (size_t i= 1; i < arguments.size(); i++)
        make_all_exact(arguments[i].GetExpressionMutable());
      return changed;
    }
    if (expression.GetExpressionClass() == ExpressionClass::SUBQUERY)
    {
      auto &subquery= expression.Cast<duckdb::SubqueryExpression>();
      if (subquery.GetSubqueryType() != duckdb::SubqueryType::SCALAR)
        return false;
      const auto old= subquery.Copy();
      adapt_result(*subquery.SubqueryMutable()->node, true);
      return !subquery.Equals(*old);
    }
    if (!is_function(expression, {"round", "floor", "ceil", "ceiling"}))
      return false;
    auto &arguments=
        expression.Cast<FunctionExpression>().GetArgumentsMutable();
    if (arguments.empty() ||
        !is_function(arguments[0].GetExpression(), {MARIADB_QUOTIENT}) ||
        (arguments.size() > 1 &&
         arguments[1].GetExpression().GetExpressionClass() !=
             ExpressionClass::CONSTANT))
      return false;
    set_name(*arguments[0].GetExpressionMutable(), MARIADB_FULL_QUOTIENT);
    return true;
  }

  /* GROUP BY takes the column, ORDER BY the alias, but not in an expression */
  static bool hides_column(const duckdb::SelectNode &select,
                           const ParsedExpression &group)
  {
    if (group.GetExpressionClass() != ExpressionClass::COLUMN_REF ||
        group.Cast<duckdb::ColumnRefExpression>().IsQualified())
      return false;
    const auto name= group.GetName();
    return std::any_of(select.select_list.begin(), select.select_list.end(),
                       [&](const ParsedPtr &expression) {
                         return expression->HasAlias() &&
                                Identifier(expression->GetAlias()) ==
                                    Identifier(name) &&
                                !expression->Equals(group);
                       });
  }

  void sort_rollup(duckdb::SelectNode &select)
  {
    using duckdb::OrderByNullType;
    using duckdb::OrderType;
    if (select.groups.grouping_sets.size() < 2)
      return;
    bool is_distinct= false;
    for (const auto &modifier : select.modifiers)
      if (modifier->type == duckdb::ResultModifierType::ORDER_MODIFIER)
        return;
      else
        is_distinct|=
            modifier->type != duckdb::ResultModifierType::LIMIT_MODIFIER;
    if (is_distinct)
    {
      m_refusal= "DISTINCT and WITH ROLLUP without ORDER BY";
      return;
    }
    auto order= duckdb::make_uniq<duckdb::OrderModifier>();
    for (const auto &group : select.groups.group_expressions)
    {
      auto key= group->Copy();
      if (key->GetExpressionClass() == ExpressionClass::CONSTANT)
      {
        /* GROUP BY 1 */
        const size_t position= std::strtoul(key->ToString().c_str(), nullptr, 10);
        if (position < 1 || position > select.select_list.size())
          return;
        key= select.select_list[position - 1]->Copy();
      }
      key->ClearAlias();
      duckdb::vector<ParsedPtr> arguments;
      arguments.push_back(key->Copy());
      order->orders.emplace_back(
          OrderType::ASCENDING, OrderByNullType::NULLS_FIRST,
          duckdb::make_uniq<duckdb::OperatorExpression>(
              duckdb::ExpressionType::GROUPING_FUNCTION, std::move(arguments)));
      /* SELECT 2, ... GROUP BY 1: the same in all rows, and no position */
      if (key->GetExpressionClass() == ExpressionClass::CONSTANT)
        continue;
      if (hides_column(select, *key))
      {
        duckdb::vector<ParsedPtr> column;
        column.push_back(std::move(key));
        key= duckdb::make_uniq<duckdb::OperatorExpression>(
            duckdb::ExpressionType::OPERATOR_COALESCE, std::move(column));
      }
      order->orders.emplace_back(OrderType::ASCENDING,
                                 OrderByNullType::NULLS_FIRST, std::move(key));
    }
    select.modifiers.insert(select.modifiers.begin(), std::move(order));
  }

  const unsigned m_increment;
  const bool m_merges_derived;
  const bool m_pipes_as_concat;
  const bool m_has_text_extremes, m_sums_only_texts, m_shows_dates_or_texts;
  const uint64_t m_concat_bytes;
  std::string m_refusal;
};

} // namespace

std::string adapt_mariadb_statement(duckdb::SelectStatement &statement,
                                    unsigned div_precision_increment,
                                    bool merges_derived, bool pipes_as_concat,
                                    const StatementNames &names,
                                    uint64_t concat_bytes)
{
  StatementAdapter adapter(div_precision_increment, merges_derived,
                           pipes_as_concat, names, concat_bytes);
  adapter.adapt(*statement.node);
  adapter.adapt_result(*statement.node);
  adapter.sort_rollup(*statement.node);
  return adapter.refusal();
}

/* A part without columns, unless it means the same in both */
static bool is_other_constant(const ParsedExpression &condition)
{
  auto is_number= [](const ParsedExpression &expression) {
    return expression.GetExpressionClass() == ExpressionClass::CONSTANT &&
           expression.ToString().find('\'') == std::string::npos;
  };
  if (condition.GetExpressionClass() == ExpressionClass::CONJUNCTION)
  {
    bool found= false;
    ParsedExpressionIterator::EnumerateChildren(
        condition, [&](const ParsedExpression &child) {
          found= found || is_other_constant(child);
        });
    return found;
  }
  if (is_number(condition))
    return false;
  bool numbers= condition.GetExpressionClass() == ExpressionClass::COMPARISON;
  ParsedExpressionIterator::EnumerateChildren(
      condition,
      [&](const ParsedExpression &child) { numbers&= is_number(child); });
  if (numbers)
    return false;
  std::function<bool(const ParsedExpression &)> reads=
      [&](const ParsedExpression &expression) {
        bool found=
            expression.GetExpressionClass() == ExpressionClass::COLUMN_REF ||
            expression.GetExpressionClass() == ExpressionClass::SUBQUERY;
        ParsedExpressionIterator::EnumerateChildren(
            expression, [&](const ParsedExpression &child) {
              found= found || reads(child);
            });
        return found;
      };
  return !reads(condition);
}

static ParsedPtr row_id_of(const duckdb::SelectNode &select)
{
  const auto &table= select.from_table->Cast<duckdb::BaseTableRef>();
  return duckdb::make_uniq<duckdb::ColumnRefExpression>(
      Identifier("rowid"),
      table.alias.empty() ? table.GetQualifiedName().Name() : table.alias);
}

duckdb::unique_ptr<duckdb::SelectStatement>
rows_to_change(duckdb::SQLStatement &statement)
{
  auto select= duckdb::make_uniq<duckdb::SelectNode>();
  auto take= [&](auto &node) {
    if (!node.returning_list.empty() || !node.cte_map.map.empty() ||
        !node.table ||
        node.table->type != duckdb::TableReferenceType::BASE_TABLE)
      throw duckdb::InvalidInputException("an UPDATE or DELETE of another form");
    select->from_table= std::move(node.table);
  };
  if (statement.type == duckdb::StatementType::UPDATE_STATEMENT)
  {
    auto &node= *statement.Cast<duckdb::UpdateStatement>().node;
    if (node.from_table)
      throw duckdb::InvalidInputException("an UPDATE of another form");
    take(node);
    select->where_clause= std::move(node.set_info->condition);
    for (auto &value : node.set_info->expressions)
      select->select_list.push_back(std::move(value));
  }
  else
  {
    auto &node= *statement.Cast<duckdb::DeleteStatement>().node;
    if (!node.using_clauses.empty())
      throw duckdb::InvalidInputException("a DELETE of another form");
    take(node);
    select->where_clause= std::move(node.condition);
  }
  if (select->where_clause && is_other_constant(*select->where_clause))
    throw duckdb::InvalidInputException("a constant as a condition");
  if (select->select_list.empty())
    select->select_list.push_back(row_id_of(*select));
  auto result= duckdb::make_uniq<duckdb::SelectStatement>();
  result->node= std::move(select);
  result->query= statement.query;
  result->stmt_location= statement.stmt_location;
  result->named_param_map= statement.named_param_map;
  return result;
}

ChangeOfRows::ChangeOfRows(const duckdb::SelectStatement &rows)
    : m_rows(duckdb::unique_ptr_cast<duckdb::SQLStatement,
                                     duckdb::SelectStatement>(rows.Copy()))
{
}

ChangeOfRows::~ChangeOfRows()= default;

static duckdb::unique_ptr<duckdb::SQLStatement> parse_one(const std::string &sql)
{
  auto parser= duckdb::Parser::GetBuiltinParser();
  parser.ParseQuery(sql);
  if (parser.statements.size() != 1)
    throw duckdb::InvalidInputException("one statement is expected");
  return std::move(parser.statements[0]);
}

duckdb::unique_ptr<duckdb::SQLStatement> ChangeOfRows::row_ids() const
{
  auto statement= m_rows->Copy();
  auto &select= statement->Cast<duckdb::SelectStatement>()
                    .node->Cast<duckdb::SelectNode>();
  select.select_list.clear();
  select.select_list.push_back(row_id_of(select));
  return statement;
}

duckdb::unique_ptr<duckdb::SQLStatement>
ChangeOfRows::row_ids_into(const std::string &create) const
{
  auto statement= parse_one(create + " AS SELECT 1");
  auto &info= statement->Cast<duckdb::CreateStatement>()
                  .info->Cast<duckdb::CreateTableInfo>();
  info.query= duckdb::unique_ptr_cast<duckdb::SQLStatement,
                                      duckdb::SelectStatement>(row_ids());
  return statement;
}

duckdb::unique_ptr<duckdb::SQLStatement>
ChangeOfRows::query(const std::string &sql) const
{
  auto rows= duckdb::unique_ptr_cast<duckdb::SQLStatement,
                                     duckdb::SelectStatement>(m_rows->Copy());
  auto &select= rows->node->Cast<duckdb::SelectNode>();
  auto &list= select.select_list;
  list.insert(list.begin(), row_id_of(select));
  list.insert(list.begin(), duckdb::make_uniq<duckdb::StarExpression>());
  auto statement= parse_one(sql);
  std::function<void(duckdb::unique_ptr<duckdb::TableRef> &)> read_rows=
      [&](duckdb::unique_ptr<duckdb::TableRef> &table) {
        if (table->type == duckdb::TableReferenceType::SUBQUERY)
          read_rows(table->Cast<duckdb::SubqueryRef>()
                        .subquery->node->Cast<duckdb::SelectNode>()
                        .from_table);
        else
          table= duckdb::make_uniq<duckdb::SubqueryRef>(std::move(rows));
      };
  read_rows(statement->Cast<duckdb::SelectStatement>()
                .node->Cast<duckdb::SelectNode>()
                .from_table);
  return statement;
}

duckdb::unique_ptr<duckdb::SQLStatement>
ChangeOfRows::change(const std::string &sql, bool all) const
{
  const auto &rows= m_rows->node->Cast<duckdb::SelectNode>();
  std::function<void(ParsedPtr &)> put_values= [&](ParsedPtr &expression) {
    if (expression->GetExpressionClass() == ExpressionClass::COLUMN_REF)
      for (const auto &value : rows.select_list)
        if (value->HasAlias() && value->GetAlias() == expression->GetName())
        {
          expression= value->Copy();
          expression->ClearAlias();
          return;
        }
    ParsedExpressionIterator::EnumerateChildren(*expression, put_values);
  };
  auto use= [&](duckdb::unique_ptr<duckdb::TableRef> &table,
                ParsedPtr &condition) {
    table= rows.from_table->Copy();
    if (condition)
      put_values(condition);
    if (!all || !rows.where_clause)
      return;
    if (condition)
      condition= duckdb::make_uniq<duckdb::ConjunctionExpression>(
          duckdb::ExpressionType::CONJUNCTION_AND, rows.where_clause->Copy(),
          std::move(condition));
    else
      condition= rows.where_clause->Copy();
  };
  auto statement= parse_one(sql);
  if (statement->type == duckdb::StatementType::DELETE_STATEMENT)
  {
    auto &node= *statement->Cast<duckdb::DeleteStatement>().node;
    use(node.table, node.condition);
    return statement;
  }
  auto &node= *statement->Cast<duckdb::UpdateStatement>().node;
  for (auto &value : node.set_info->expressions)
    put_values(value);
  use(node.table, node.set_info->condition);
  return statement;
}

duckdb::unique_ptr<duckdb::SQLStatement>
count_without_limit(const duckdb::SQLStatement &statement)
{
  auto rows= duckdb::unique_ptr_cast<duckdb::SQLStatement,
                                     duckdb::SelectStatement>(statement.Copy());
  if (rows->node->type != duckdb::QueryNodeType::SELECT_NODE &&
      rows->node->type != duckdb::QueryNodeType::SET_OPERATION_NODE)
    return nullptr;
  auto &modifiers= rows->node->modifiers;
  modifiers.erase(
      std::remove_if(modifiers.begin(), modifiers.end(),
                     [](const auto &modifier) {
                       return modifier->type !=
                              duckdb::ResultModifierType::DISTINCT_MODIFIER;
                     }),
      modifiers.end());
  auto count= duckdb::make_uniq<duckdb::SelectNode>();
  count->select_list.push_back(duckdb::make_uniq<FunctionExpression>(
      Identifier("count_star"), duckdb::vector<ParsedPtr>()));
  count->from_table= duckdb::make_uniq<duckdb::SubqueryRef>(std::move(rows));
  auto result= duckdb::make_uniq<duckdb::SelectStatement>();
  result->node= std::move(count);
  return std::move(result);
}

} // namespace myduck
