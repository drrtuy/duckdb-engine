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
#include "duckdb_plan_bounds.h"
#include "duckdb_unsuitable_text.h"
#include "duckdb_plan_columns.h"
#include "mariadb_dialect.h"

#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/parser/keyword_helper.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"

#include <algorithm>
#include <cstring>

namespace myduck
{

bool is_text_as_time(const duckdb::Expression &expression)
{
  if (expression.GetExpressionClass() !=
          duckdb::ExpressionClass::BOUND_FUNCTION ||
      !duckdb::BoundCastExpression::IsCast(expression))
    return false;
  const auto &cast= expression.Cast<duckdb::BoundFunctionExpression>();
  const auto type= duckdb::BoundCastExpression::TargetType(cast).id();
  return (type == duckdb::LogicalTypeId::DATE ||
          type == duckdb::LogicalTypeId::TIMESTAMP ||
          type == duckdb::LogicalTypeId::TIMESTAMP_TZ ||
          type == duckdb::LogicalTypeId::TIME) &&
         duckdb::BoundCastExpression::SourceType(cast).id() ==
             duckdb::LogicalTypeId::VARCHAR &&
         !duckdb::BoundCastExpression::Child(cast).IsFoldable();
}

const duckdb::Expression *date_in_text(const duckdb::Expression &expression)
{
  if (expression.GetExpressionClass() == duckdb::ExpressionClass::BOUND_COLUMN_REF)
    return expression.GetReturnType().id() == duckdb::LogicalTypeId::DATE
               ? &expression
               : nullptr;
  if (expression.GetExpressionClass() != duckdb::ExpressionClass::BOUND_FUNCTION ||
      expression.GetReturnType().id() != duckdb::LogicalTypeId::VARCHAR)
    return nullptr;
  const auto &function= expression.Cast<duckdb::BoundFunctionExpression>();
  const auto &name= function.Function().GetName();
  if (function.GetChildren().size() != 1 ||
      (name != duckdb::Identifier("concat") &&
       name != duckdb::Identifier(MARIADB_CAST_MARKER) &&
       !duckdb::BoundCastExpression::IsCast(expression)))
    return nullptr;
  return date_in_text(*function.GetChildren()[0]);
}

namespace
{

using duckdb::Expression;
using duckdb::ExpressionClass;
using duckdb::ExpressionType;
using duckdb::LogicalOperator;
using duckdb::LogicalOperatorType;

/** Where a value comes from: an expression of the columns of a table */
struct Source
{
  const duckdb::LogicalGet *table;
  std::string sql;
  /* If it is the text of a DATE or DATETIME column: the name of that */
  std::string date;
};

/** More than one for a UNION. None if they are not known. */
struct Sources
{
  std::vector<Source> list;
  bool unknown= false;
};

/** REPLACE(text, '.', '-'), where the collation does not matter */
bool replaces_no_letters(const Expression &expression)
{
  const auto &function= expression.Cast<duckdb::BoundFunctionExpression>();
  if (function.Function().GetName() != duckdb::Identifier("replace") ||
      function.GetChildren()[1]->GetExpressionClass() !=
          ExpressionClass::BOUND_CONSTANT)
    return false;
  const std::string text= function.GetChildren()[1]->ToString();
  return std::all_of(text.begin(), text.end(),
                     [](unsigned char c) { return c < 128 && !isalpha(c); });
}

/** The text is the same whether the plan is rewritten for MariaDB or not */
bool keeps_text(const Expression &expression)
{
  const auto &type= expression.GetReturnType();
  const bool is_known= type.IsIntegral() ||
                       type.id() == duckdb::LogicalTypeId::VARCHAR ||
                       type.id() == duckdb::LogicalTypeId::BOOLEAN ||
                       type.id() == duckdb::LogicalTypeId::DATE ||
                       type.id() == duckdb::LogicalTypeId::TIMESTAMP ||
                       type.id() == duckdb::LogicalTypeId::SQLNULL;
  switch (expression.GetExpressionClass())
  {
  case ExpressionClass::BOUND_COLUMN_REF:
    if (type.id() == duckdb::LogicalTypeId::BLOB)
      return true;
    [[fallthrough]];
  case ExpressionClass::BOUND_CONSTANT:
    return is_known;
  case ExpressionClass::BOUND_FUNCTION: {
    if (!is_known)
      return false;
    const auto &name=
        expression.Cast<duckdb::BoundFunctionExpression>().Function().GetName();
    bool known= duckdb::BoundCastExpression::IsCast(expression);
    for (const char *function :
         {"concat", "concat_ws", "left", "right", "substring", "substr",
          "mariadb_substr", "mariadb_right", "lpad", "rpad",
          "mariadb_date_format", "mariadb_datetime", "+", "-", "year", "month",
          "day", "mariadb_json_value", "mariadb_json_extract", "json_unquote",
          MARIADB_CAST_MARKER})
      known|= name == duckdb::Identifier(function);
    known|= replaces_no_letters(expression);
    if (!known)
      return false;
    break;
  }
  default:
    return false;
  }
  bool all= true;
  duckdb::ExpressionIterator::EnumerateChildren(
      expression,
      [&](const Expression &child) { all= all && keeps_text(child); });
  return all;
}

bool is_plain_type(const duckdb::LogicalType &type)
{
  return type.IsIntegral() || type.id() == duckdb::LogicalTypeId::DECIMAL ||
         type.id() == duckdb::LogicalTypeId::DATE;
}

/** A condition on numbers and dates, which every collation reads alike */
bool is_plain_condition(const Expression &expression, bool top= true)
{
  const auto type= expression.GetExpressionType();
  const auto kind= expression.GetExpressionClass();
  if (!top && (kind == ExpressionClass::BOUND_COLUMN_REF ||
               kind == ExpressionClass::BOUND_CONSTANT))
    return is_plain_type(expression.GetReturnType());
  const bool compares=
      duckdb::BoundComparisonExpression::IsComparison(expression) ||
      type == ExpressionType::COMPARE_IN ||
      type == ExpressionType::COMPARE_BETWEEN;
  if (top ? !compares
          : kind != ExpressionClass::BOUND_FUNCTION ||
                !duckdb::BoundCastExpression::IsCast(expression) ||
                !is_plain_type(expression.GetReturnType()))
    return false;
  bool all= true;
  duckdb::ExpressionIterator::EnumerateChildren(
      expression, [&](const Expression &child) {
        all= all && is_plain_condition(child, false);
      });
  return all;
}

class UnsuitableText : private PlanColumns<Sources>
{
public:
  UnsuitableText(LogicalOperator &plan, std::vector<std::string> &queries)
      : PlanColumns(plan), m_plan(plan), m_queries(queries)
  {
    visit(plan);
  }
  /* Only the first step of a recursion is found */
  bool known() const { return !m_reads_text || (m_known && !m_recurses); }

private:
  Sources find(const Expression &expression,
               const LogicalOperator &op) const override
  {
    if (expression.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF)
      return of_column(expression.Cast<duckdb::BoundColumnRefExpression>(), op);
    /* One of the values. DuckDB takes the first text of a group by collation. */
    if (expression.GetExpressionClass() == ExpressionClass::BOUND_AGGREGATE)
    {
      const auto &aggregate=
          expression.Cast<duckdb::BoundAggregateExpression>();
      for (const char *name : {"first", "any_value", "min", "max"})
        if (aggregate.Function().GetName() == duckdb::Identifier(name))
          return find(*aggregate.GetChildren()[0], op);
      return Sources();
    }
    Sources result;
    if (!keeps_text(expression) && !is_plain_condition(expression))
      return result;
    auto copy= expression.Copy();
    const duckdb::LogicalGet *table= nullptr;
    if (!name_columns(copy, op, table) || !table)
      return result;
    const auto *date= date_in_text(*copy);
    result.list.push_back({table, copy->ToString(), date ? date->ToString() : ""});
    return result;
  }

  Sources of_table(const duckdb::LogicalGet &get, size_t column) const override
  {
    Sources result;
    if (get.GetTable())
      result.list.push_back(
          {&get, duckdb::KeywordHelper::WriteQuoted(
                     get.names[column].GetIdentifierName(), '"'),
           ""});
    return result;
  }

  Sources merge(Sources all, Sources one) const override
  {
    all.unknown|= one.unknown || one.list.empty();
    all.list.insert(all.list.end(), one.list.begin(), one.list.end());
    return all;
  }

  /** Puts the names in the table in place of the columns of the plan */
  bool name_columns(duckdb::unique_ptr<Expression> &expression,
                    const LogicalOperator &op,
                    const duckdb::LogicalGet *&table) const
  {
    if (expression->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF)
    {
      const auto &column=
          expression->Cast<duckdb::BoundColumnRefExpression>();
      const Sources sources= of_column(column, op);
      if (sources.unknown || sources.list.size() != 1 ||
          (table && table != sources.list[0].table))
        return false;
      table= sources.list[0].table;
      expression= duckdb::make_uniq<duckdb::BoundColumnRefExpression>(
          duckdb::Identifier(sources.list[0].sql), column.GetReturnType(),
          column.Binding());
      return true;
    }
    bool all= true;
    duckdb::ExpressionIterator::EnumerateChildren(
        *expression, [&](duckdb::unique_ptr<Expression> &child) {
          all= all && name_columns(child, op, table);
        });
    return all;
  }

  static bool keeps_rows(const LogicalOperator &op)
  {
    switch (op.type)
    {
    case LogicalOperatorType::LOGICAL_GET:
    case LogicalOperatorType::LOGICAL_FILTER:
    case LogicalOperatorType::LOGICAL_CROSS_PRODUCT:
      break;
    case LogicalOperatorType::LOGICAL_COMPARISON_JOIN:
      if (op.Cast<duckdb::LogicalComparisonJoin>().join_type !=
          duckdb::JoinType::INNER)
        return false;
      break;
    default:
      return false;
    }
    return std::all_of(op.children.begin(), op.children.end(),
                       [](const auto &child) { return keeps_rows(*child); });
  }

  /** Rows that the statement drops may have any text */
  void note_conditions(LogicalOperator &op)
  {
    if (op.type == LogicalOperatorType::LOGICAL_FILTER && keeps_rows(op))
      for (const auto &expression : op.expressions)
        note_condition(*expression, op);
    for (auto &child : op.children)
      note_conditions(*child);
  }

  void note_condition(const Expression &expression, const LogicalOperator &op)
  {
    if (expression.GetExpressionType() == ExpressionType::CONJUNCTION_AND)
    {
      duckdb::ExpressionIterator::EnumerateChildren(
          expression,
          [&](const Expression &child) { note_condition(child, op); });
      return;
    }
    if (!is_plain_condition(expression))
      return;
    const Sources sources= find(expression, op);
    if (!sources.unknown && sources.list.size() == 1)
      m_conditions.push_back(sources.list[0]);
  }

  void visit(LogicalOperator &op)
  {
    m_recurses|= op.type == LogicalOperatorType::LOGICAL_RECURSIVE_CTE;
    const bool joins=
        op.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN ||
        op.type == LogicalOperatorType::LOGICAL_DELIM_JOIN;
    duckdb::LogicalOperatorVisitor::EnumerateExpressions(
        op, [&](duckdb::unique_ptr<Expression> *expression) {
          visit(**expression, op, joins);
        });
    for (auto &child : op.children)
      visit(*child);
  }

  void visit(const Expression &expression, const LogicalOperator &op,
             bool is_compared)
  {
    if (is_text_as_time(expression))
    {
      const auto &cast= expression.Cast<duckdb::BoundFunctionExpression>();
      const auto type= duckdb::BoundCastExpression::TargetType(cast).id();
      add(duckdb::BoundCastExpression::Child(cast), op, MARIADB_OTHER_TIME "(",
          std::string(", '") +
              (type == duckdb::LogicalTypeId::DATE   ? "DATE"
               : type == duckdb::LogicalTypeId::TIME ? "TIME"
                                                     : "TIMESTAMP") +
              "', " + (is_compared ? "true)" : "false)"));
    }
    if (const Expression *text= text_of_date(expression))
      add(*text, op, MARIADB_OTHER_TIME "(", ", 'TIMESTAMP', true)");
    if (makes_text(expression))
      duckdb::ExpressionIterator::EnumerateChildren(
          expression, [&](const Expression &child) {
            if (child.GetReturnType().id() == duckdb::LogicalTypeId::BLOB &&
                !child.IsFoldable())
              add(child, op, MARIADB_OTHER_BYTES "(", ")");
          });
    const auto type= expression.GetExpressionType();
    const bool compares=
        duckdb::BoundComparisonExpression::IsComparison(expression) ||
        type == ExpressionType::COMPARE_BETWEEN ||
        type == ExpressionType::COMPARE_IN ||
        type == ExpressionType::COMPARE_NOT_IN;
    duckdb::ExpressionIterator::EnumerateChildren(
        expression,
        [&](const Expression &child) { visit(child, op, compares); });
  }

  /** The text that TO_DAYS() or UNIX_TIMESTAMP() reads itself */
  static const Expression *text_of_date(const Expression &expression)
  {
    auto text_of= [](const Expression &call, const char *name) {
      const Expression *text= nullptr;
      if (call.GetExpressionClass() == ExpressionClass::BOUND_FUNCTION)
      {
        const auto &function= call.Cast<duckdb::BoundFunctionExpression>();
        if (function.Function().GetName() == duckdb::Identifier(name) &&
            !function.GetChildren().empty())
          text= function.GetChildren()[0].get();
      }
      return text;
    };
    const Expression *text= text_of(expression, "to_days");
    if (const auto *time= text_of(expression, "mariadb_unix_timestamp"))
      text= text_of(*time, "mariadb_datetime");
    return text && !text->IsFoldable() &&
                   text->GetReturnType().id() == duckdb::LogicalTypeId::VARCHAR
               ? text
               : nullptr;
  }

  static bool makes_text(const Expression &expression)
  {
    if (expression.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION ||
        expression.GetReturnType().id() != duckdb::LogicalTypeId::VARCHAR)
      return false;
    const auto &name=
        expression.Cast<duckdb::BoundFunctionExpression>().Function().GetName();
    return duckdb::BoundCastExpression::IsCast(expression) ||
           name == duckdb::Identifier("concat") ||
           name == duckdb::Identifier("concat_ws");
  }

  void add(const Expression &expression, const LogicalOperator &op,
           const char *begin, const std::string &end)
  {
    if (!m_reads_text)
      note_conditions(m_plan);
    const Sources sources= find(expression, op);
    m_reads_text= true;
    m_known= m_known && !sources.unknown && !sources.list.empty();
    for (const auto &source : sources.list)
    {
      const auto table= source.table->GetTable();
      std::string query=
          "SELECT 1 FROM " +
          duckdb::KeywordHelper::WriteQuoted(
              table->ParentSchema().name.GetIdentifierName(), '"') +
          "." +
          duckdb::KeywordHelper::WriteQuoted(table->name.GetIdentifierName(),
                                             '"') +
          " WHERE " +
          (!source.date.empty() && !strcmp(begin, MARIADB_OTHER_TIME "(") &&
                   end.find("'TIME'") == std::string::npos
               /* All other dates are read as they were written */
               ? source.date + " < DATE '0001-01-01'"
               : begin + source.sql + end);
      for (const auto &condition : m_conditions)
        if (condition.table == source.table)
          query+= " AND " + condition.sql;
      query+= " LIMIT 1";
      if (std::find(m_queries.begin(), m_queries.end(), query) ==
          m_queries.end())
        m_queries.push_back(query);
    }
  }

  LogicalOperator &m_plan;
  std::vector<std::string> &m_queries;
  std::vector<Source> m_conditions;
  bool m_known= true, m_reads_text= false, m_recurses= false;
};

} // namespace

bool find_unsuitable_text(LogicalOperator &plan, std::vector<std::string> &queries)
{
  return UnsuitableText(plan, queries).known();
}

} // namespace myduck
