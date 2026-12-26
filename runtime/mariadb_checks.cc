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

#include "mariadb_checks.h"
#include "mariadb_query_nodes.h"
#include "duckdb_mariadb_json.h"
#include "duckdb_mariadb_round.h"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/vector/unified_vector_format.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/parser/expression/case_expression.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/comparison_expression.hpp"
#include "duckdb/parser/expression/conjunction_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/operator_expression.hpp"
#include "duckdb/parser/expression/star_expression.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <string_view>

namespace myduck
{

using duckdb::FunctionExpression;
using duckdb::LogicalType;

namespace
{

const char *const CHECKED_DIVISOR= "mariadb_checked_divisor";
const char *const CHECKED_DATE= "mariadb_checked_date";
const char *const NOTED= "mariadb_noted";
const char *const NOTED_NULL= MARIADB_NOTED_NULL;
/* A number that is out of range in MariaDB: infinity, or no BIGINT */
const char *const NOTED_RANGE= "mariadb_noted_range";
const char *const NOTED_SIGNED_RANGE= "mariadb_noted_signed_range";
const char *const NEXT_STEP= "mariadb_next_step";
const char *const STEP_COLUMN= "mariadb recursion step";

bool is_function(const ParsedExpression &expression,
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

bool is_interval(const ParsedExpression &expression)
{
  return is_function(expression,
                     {"to_years", "to_quarters", "to_months", "to_weeks",
                      "to_days", "to_hours", "to_minutes", "to_seconds",
                      "to_milliseconds", "to_microseconds"}) ||
         (expression.GetExpressionClass() == ExpressionClass::CAST &&
          expression.Cast<duckdb::CastExpression>().TargetType().ToString() ==
              "INTERVAL");
}

bool reads_rows(const ParsedExpression &expression)
{
  bool found=
      expression.GetExpressionClass() == ExpressionClass::COLUMN_REF ||
      expression.GetExpressionClass() == ExpressionClass::SUBQUERY;
  ParsedExpressionIterator::EnumerateChildren(
      expression, [&](const ParsedExpression &child) {
        found= found || reads_rows(child);
      });
  return found;
}

class StrictChecks
{
public:
  explicit StrictChecks(const StatementChecks &checks) : m_checks(checks) {}

  const std::string &refusal() const { return m_refusal; }

  void add(QueryNode &root)
  {
    std::vector<SelectNode *> selects;
    collect_results(root, selects);
    for (auto *select : selects)
      for (auto &expression : select->select_list)
        m_results.push_back(&expression);
    auto visit= [&](QueryNode &node) {
      if (node.type != QueryNodeType::SELECT_NODE)
        return;
      auto &select= node.Cast<SelectNode>();
      m_has_groups= has_groups(select);
      const auto shown= shown_keys(select);
      auto refuse= [&](ParsedPtr &expression) {
        if (std::find(m_results.begin(), m_results.end(), &expression) ==
                m_results.end() &&
            std::find(shown.begin(), shown.end(), expression.get()) ==
                shown.end() &&
            needs_check(*expression))
          refuse_strict();
      };
      visit_expressions(select, refuse);
      if (select.from_table)
        visit_tables(*select.from_table, refuse, [](duckdb::SubqueryRef &) {});
      for (auto &expression : select.select_list)
        if ((m_checks.changed_before && needs_check(*expression)) ||
            is_conditional(*expression))
          refuse_strict();
    };
    visit_nodes(root, visit);
    if (m_refusal.empty())
      for (auto *select : selects)
      {
        m_has_groups= has_groups(*select);
        for (auto &expression : select->select_list)
          check(expression);
      }
  }

private:
  void refuse_strict()
  {
    m_refusal= "a strict sql_mode may refuse the result of a calculation";
  }

  static bool has_groups(const SelectNode &select)
  {
    return !select.groups.group_expressions.empty() &&
           select.groups.grouping_sets.size() < 2;
  }

  static std::vector<const ParsedExpression *> shown_keys(SelectNode &select)
  {
    std::vector<const ParsedExpression *> keys;
    ParsedExpressionIterator::EnumerateQueryNodeModifiers(
        select, [&](ParsedPtr &key) {
          if (std::any_of(select.select_list.begin(), select.select_list.end(),
                          [&](const ParsedPtr &expression) {
                            return expression->Equals(*key);
                          }))
            keys.push_back(key.get());
        });
    return keys;
  }

  bool is_conditional(const ParsedExpression &expression) const
  {
    const auto type= expression.GetExpressionType();
    const bool may_stop=
        expression.GetExpressionClass() == ExpressionClass::CONJUNCTION ||
        expression.GetExpressionClass() == ExpressionClass::COMPARISON ||
        expression.GetExpressionClass() == ExpressionClass::BETWEEN ||
        is_function(expression,
                    {"greatest", "least", "nullif", "concat", "concat_ws"}) ||
        type == duckdb::ExpressionType::COMPARE_IN ||
        type == duckdb::ExpressionType::COMPARE_NOT_IN;
    bool found= false;
    size_t child_number= 0;
    ParsedExpressionIterator::EnumerateChildren(
        expression, [&](const ParsedExpression &child) {
          found= found || is_conditional(child) ||
                 (may_stop && child_number && needs_check(child));
          child_number++;
        });
    return found || is_refused(expression);
  }

  bool is_refused(const ParsedExpression &expression) const
  {
    return m_checks.dates &&
           is_function(expression,
                       {"ln", "log", "log2", "log10", "str_to_date"}) &&
           reads_rows(expression);
  }

  static bool has_limit(const QueryNode &node)
  {
    return std::any_of(
        node.modifiers.begin(), node.modifiers.end(), [](const auto &modifier) {
          return modifier->type == duckdb::ResultModifierType::LIMIT_MODIFIER;
        });
  }

  static void collect_results(QueryNode &node, std::vector<SelectNode *> &results)
  {
    if (has_limit(node))
      return;
    if (node.type == QueryNodeType::SET_OPERATION_NODE)
      for (auto &child : node.Cast<duckdb::SetOperationNode>().children)
        collect_results(*child, results);
    if (node.type == QueryNodeType::SELECT_NODE)
      results.push_back(&node.Cast<SelectNode>());
  }

  static bool is_other_than_zero(const ParsedExpression &divisor)
  {
    return divisor.GetExpressionClass() == ExpressionClass::CONSTANT &&
           std::strtod(divisor.ToString().c_str(), nullptr) != 0;
  }

  /* AVG(x): the sum is NULL if the number of its values is 0 */
  static bool is_average(const ParsedExpression &sum,
                         const ParsedExpression &count)
  {
    if (!is_function(sum, {"sum"}) || !is_function(count, {"count"}))
      return false;
    auto as_sum= count.Copy();
    as_sum->Cast<FunctionExpression>().SetFunctionName("sum");
    return as_sum->Equals(sum);
  }

  bool is_division(const ParsedExpression &expression) const
  {
    if (!m_checks.division ||
        !is_function(expression,
                     {"/", "%", "//", "mod", "divide", "fmod", MARIADB_QUOTIENT,
                      MARIADB_FULL_QUOTIENT, MARIADB_EXACT_QUOTIENT}))
      return false;
    const auto &arguments=
        expression.Cast<FunctionExpression>().GetArguments();
    return arguments.size() > 1 &&
           !is_other_than_zero(arguments[1].GetExpression()) &&
           !is_average(arguments[0].GetExpression(),
                       arguments[1].GetExpression()) &&
           !(m_has_groups && is_function(arguments[1].GetExpression(),
                                         {"count_star"}));
  }

  bool is_date_sum(const ParsedExpression &expression) const
  {
    if (!m_checks.dates ||
        !is_function(expression, {"+", "-", "date_add", "date_sub", "adddate",
                                  "subdate"}))
      return false;
    const auto &arguments=
        expression.Cast<FunctionExpression>().GetArguments();
    return arguments.size() == 2 &&
           (is_function(expression, {"adddate", "subdate"}) ||
            is_interval(arguments[0].GetExpression()) ||
            is_interval(arguments[1].GetExpression())) &&
           reads_rows(expression);
  }

  bool needs_check(const ParsedExpression &expression) const
  {
    bool found= is_division(expression) || is_date_sum(expression) ||
                is_refused(expression);
    ParsedExpressionIterator::EnumerateChildren(
        expression, [&](const ParsedExpression &child) {
          found= found || needs_check(child);
        });
    return found;
  }

  static ParsedPtr is_null(const ParsedExpression &expression)
  {
    return duckdb::make_uniq<duckdb::OperatorExpression>(
        duckdb::ExpressionType::OPERATOR_IS_NULL, expression.Copy());
  }

  static ParsedPtr call(const char *name, ParsedPtr value, ParsedPtr passes)
  {
    duckdb::vector<ParsedPtr> arguments;
    arguments.push_back(std::move(value));
    arguments.push_back(std::move(passes));
    return duckdb::make_uniq<FunctionExpression>(Identifier(name),
                                                 std::move(arguments));
  }

  void check(ParsedPtr &expression) const
  {
    ParsedExpressionIterator::EnumerateChildren(
        *expression, [&](ParsedPtr &child) { check(child); });
    if (is_division(*expression))
    {
      auto &arguments=
          expression->Cast<FunctionExpression>().GetArgumentsMutable();
      auto &divisor= arguments[1].GetExpressionMutable();
      divisor= call(CHECKED_DIVISOR, std::move(divisor),
                    is_null(arguments[0].GetExpression()));
    }
    if (is_date_sum(*expression))
    {
      const auto &arguments=
          expression->Cast<FunctionExpression>().GetArguments();
      auto passes= duckdb::make_uniq<duckdb::ConjunctionExpression>(
          duckdb::ExpressionType::CONJUNCTION_OR,
          is_null(arguments[0].GetExpression()),
          is_null(arguments[1].GetExpression()));
      const auto name= expression->GetName();
      expression=
          call(CHECKED_DATE, std::move(expression), std::move(passes));
      expression->SetAlias(name);
    }
  }

  const StatementChecks &m_checks;
  bool m_has_groups= false;
  std::vector<ParsedPtr *> m_results;
  std::string m_refusal;
};

/**
  Puts a function that notes what MariaDB would warn of around divisors, sums
  of dates and other arguments. It passes what MariaDB does not calculate, such
  as b in IF(a, b, c) if a is false.
*/
class WarningNotes
{
public:
  explicit WarningNotes(const StatementChecks &checks) : m_checks(checks) {}

  const std::string &refusal() const { return m_refusal; }

  void add(SelectNode &select)
  {
    Conditions skips;
    visit_expressions(select, [&](ParsedPtr &expression) {
      if (m_checks.division)
        check_divisions(*expression);
      note(expression, skips);
    });
  }

private:
  using Conditions= std::vector<ParsedPtr>;

  static ParsedPtr constant(duckdb::Value value)
  {
    return duckdb::ConstantExpression::FromValue(std::move(value));
  }

  static ParsedPtr is_null(const ParsedExpression &value, bool negated= false)
  {
    return duckdb::make_uniq<duckdb::OperatorExpression>(
        negated ? duckdb::ExpressionType::OPERATOR_IS_NOT_NULL
                : duckdb::ExpressionType::OPERATOR_IS_NULL,
        value.Copy());
  }

  /* A number that is too large for an INTERVAL gives NULL, too */
  static const ParsedExpression &amount_of(const ParsedExpression &value)
  {
    return value.GetExpressionClass() == ExpressionClass::FUNCTION &&
                   is_interval(value)
               ? amount_of(value.Cast<FunctionExpression>()
                               .GetArguments()[0]
                               .GetExpression())
           : value.GetExpressionClass() == ExpressionClass::CAST
               ? amount_of(value.Cast<duckdb::CastExpression>().Child())
               : value;
  }

  static ParsedPtr compare_with_zero(duckdb::ExpressionType type,
                                     const ParsedExpression &value)
  {
    return duckdb::make_uniq<duckdb::ComparisonExpression>(
        type, value.Copy(), constant(duckdb::Value::INTEGER(0)));
  }

  /* The condition, or its opposite, and what to take for NULL */
  static ParsedPtr known(const ParsedExpression &condition, bool negated,
                         bool if_null)
  {
    ParsedPtr value= duckdb::make_uniq<duckdb::CastExpression>(
        LogicalType::BOOLEAN, condition.Copy());
    if (negated)
      value= duckdb::make_uniq<duckdb::OperatorExpression>(
          duckdb::ExpressionType::OPERATOR_NOT, std::move(value));
    return duckdb::make_uniq<duckdb::OperatorExpression>(
        duckdb::ExpressionType::OPERATOR_COALESCE, std::move(value),
        constant(duckdb::Value::BOOLEAN(if_null)));
  }

  static ParsedPtr any(ParsedPtr first, const Conditions &others)
  {
    for (const auto &other : others)
      first= duckdb::make_uniq<duckdb::ConjunctionExpression>(
          duckdb::ExpressionType::CONJUNCTION_OR, std::move(first),
          other->Copy());
    return first;
  }

  static ParsedPtr call(const char *name, ParsedPtr value, ParsedPtr passes)
  {
    duckdb::vector<ParsedPtr> arguments;
    arguments.push_back(std::move(value));
    arguments.push_back(std::move(passes));
    return duckdb::make_uniq<FunctionExpression>(Identifier(name),
                                                 std::move(arguments));
  }

  static bool is_json_function(const ParsedExpression &expression)
  {
    if (expression.GetExpressionClass() != ExpressionClass::FUNCTION)
      return false;
    const std::string name= duckdb::StringUtil::Lower(
        expression.Cast<FunctionExpression>().FunctionName().GetIdentifierName());
    return (duckdb::StringUtil::StartsWith(name, "json_") ||
            duckdb::StringUtil::StartsWith(name, "mariadb_json_")) &&
           name != MARIADB_JSON_VALID;
  }

  bool is_division(const ParsedExpression &expression) const
  {
    if (!m_checks.division ||
        !is_function(expression,
                     {"/", "%", "//", "mod", "divide", "fmod", MARIADB_QUOTIENT,
                      MARIADB_FULL_QUOTIENT, MARIADB_EXACT_QUOTIENT}))
      return false;
    const auto &arguments= expression.Cast<FunctionExpression>().GetArguments();
    if (arguments.size() < 2)
      return false;
    const auto &divisor= arguments[1].GetExpression();
    return divisor.GetExpressionClass() != ExpressionClass::CONSTANT ||
           std::strtod(divisor.ToString().c_str(), nullptr) == 0;
  }

  static bool is_date_sum(const ParsedExpression &expression)
  {
    if (!is_function(expression, {"+", "-", "date_add", "date_sub", "adddate",
                                  "subdate"}))
      return false;
    const auto &arguments= expression.Cast<FunctionExpression>().GetArguments();
    return arguments.size() == 2 &&
           (is_function(expression, {"adddate", "subdate"}) ||
            is_interval(arguments[0].GetExpression()) ||
            is_interval(arguments[1].GetExpression()));
  }

  static bool is_logarithm(const ParsedExpression &expression)
  {
    return is_function(expression, {"ln", "log", "log2", "log10"});
  }

  static bool is_noted_if_null(const ParsedExpression &expression)
  {
    return is_date_sum(expression) || is_function(expression, {"str_to_date"});
  }

  static bool is_calculation(const ParsedExpression &expression)
  {
    return is_function(expression, {"+", "-", "*"});
  }

  bool needs_note(const ParsedExpression &expression,
                  bool in_subquery= false) const
  {
    bool found= is_division(expression) || is_noted_if_null(expression) ||
                is_logarithm(expression) || is_json_function(expression) ||
                (!in_subquery && is_calculation(expression));
    if (expression.GetExpressionClass() == ExpressionClass::SUBQUERY)
      ParsedExpressionIterator::EnumerateQueryNodeChildren(
          *expression.Copy()->Cast<duckdb::SubqueryExpression>()
               .SubqueryMutable()
               ->node,
          [&](ParsedPtr &child) { found= found || needs_note(*child, true); });
    ParsedExpressionIterator::EnumerateChildren(
        expression, [&](const ParsedExpression &child) {
          found= found || needs_note(child, in_subquery);
        });
    return found;
  }

  /* Every operand is calculated only if none of those before it ends it */
  template <typename SKIP>
  void note_in_turn(ParsedExpression &expression, Conditions &skips, SKIP skip)
  {
    const size_t known_skips= skips.size();
    ParsedExpressionIterator::EnumerateChildren(
        expression, [&](ParsedPtr &child) {
          ParsedPtr next= skip(*child);
          note(child, skips);
          skips.push_back(std::move(next));
        });
    skips.resize(known_skips);
  }

  void note_choice(duckdb::CaseExpression &choice, Conditions &skips)
  {
    const size_t known_skips= skips.size();
    for (auto &check : choice.CaseChecksMutable())
    {
      ParsedPtr is_other= known(*check.when_expr, true, true),
                is_this= known(*check.when_expr, false, false);
      note(check.when_expr, skips);
      skips.push_back(std::move(is_other));
      note(check.then_expr, skips);
      skips.back()= std::move(is_this);
    }
    if (choice.ElseMutable())
      note(choice.ElseMutable(), skips);
    skips.resize(known_skips);
  }

  void note_if(FunctionExpression &function, Conditions &skips)
  {
    auto &arguments= function.GetArgumentsMutable();
    auto &condition= arguments[0].GetExpressionMutable();
    ParsedPtr is_other= known(*condition, true, true),
              is_this= known(*condition, false, false);
    note(condition, skips);
    skips.push_back(std::move(is_other));
    note(arguments[1].GetExpressionMutable(), skips);
    skips.back()= std::move(is_this);
    note(arguments[2].GetExpressionMutable(), skips);
    skips.pop_back();
  }

  void note_children(ParsedPtr &expression, Conditions &skips)
  {
    const auto type= expression->GetExpressionType();
    if (type == duckdb::ExpressionType::CONJUNCTION_AND)
      note_in_turn(*expression, skips, [](const ParsedExpression &child) {
        return known(child, true, false);
      });
    else if (type == duckdb::ExpressionType::CONJUNCTION_OR)
      note_in_turn(*expression, skips, [](const ParsedExpression &child) {
        return known(child, false, false);
      });
    else if (type == duckdb::ExpressionType::OPERATOR_COALESCE ||
             is_function(*expression, {"ifnull", "coalesce"}))
      note_in_turn(*expression, skips, [](const ParsedExpression &child) {
        return is_null(child, true);
      });
    else if (expression->GetExpressionClass() == ExpressionClass::CASE)
      note_choice(expression->Cast<duckdb::CaseExpression>(), skips);
    else if (is_function(*expression, {"if"}) &&
             expression->Cast<FunctionExpression>().GetArguments().size() == 3)
      note_if(expression->Cast<FunctionExpression>(), skips);
    else
      ParsedExpressionIterator::EnumerateChildren(
          *expression, [&](ParsedPtr &child) { note(child, skips); });
  }

  struct DivisionCheck
  {
    bool divides= false, may_be_null= false, constant= true;
  };

  DivisionCheck check_divisions(const ParsedExpression &expression)
  {
    const auto kind= expression.GetExpressionClass();
    if (kind == ExpressionClass::CONSTANT)
    {
      const auto &literal= expression.Cast<duckdb::ConstantExpression>().GetLiteral();
      return {false, literal.kind == duckdb::LiteralKind::NULL_LITERAL, true};
    }
    DivisionCheck check;
    check.constant= kind != ExpressionClass::COLUMN_REF;
    ParsedExpressionIterator::EnumerateChildren(
        expression, [&](const ParsedExpression &child) {
          if (kind == ExpressionClass::CONJUNCTION && check.divides)
            m_refusal= "a later condition could hide division by zero";
          const auto part= check_divisions(child);
          check.divides|= part.divides;
          check.may_be_null|= part.may_be_null;
          check.constant&= part.constant;
        });
    if (check.divides && check.may_be_null)
      m_refusal= "NULL could hide division by zero";
    check.may_be_null|= check.constant;
    check.divides|= is_division(expression);
    return check;
  }

  void note(ParsedPtr &expression, Conditions &skips)
  {
    if (!needs_note(*expression))
      return;
    if (expression->GetExpressionClass() == ExpressionClass::SUBQUERY)
      m_refusal= "a warning in a subquery";
    const ParsedPtr original= expression->Copy();
    note_children(expression, skips);
    if (is_noted_if_null(*original))
    {
      const auto &arguments=
          original->Cast<FunctionExpression>().GetArguments();
      ParsedPtr passes= constant(duckdb::Value::BOOLEAN(false));
      for (const auto &argument : arguments)
        if (reads_rows(argument.GetExpression()))
          passes= duckdb::make_uniq<duckdb::ConjunctionExpression>(
              duckdb::ExpressionType::CONJUNCTION_OR, std::move(passes),
              is_null(amount_of(argument.GetExpression())));
      const auto name= original->GetName();
      expression= call(NOTED_NULL, std::move(expression),
                       any(std::move(passes), skips));
      expression->SetAlias(name);
      return;
    }
    if (original->GetExpressionClass() != ExpressionClass::FUNCTION)
      return;
    if (is_calculation(*original))
    {
      const bool negates=
          original->Cast<FunctionExpression>().GetArguments().size() == 1;
      const auto name= original->GetName();
      expression= call(negates ? NOTED_SIGNED_RANGE : NOTED_RANGE,
                       std::move(expression),
                       any(constant(duckdb::Value::BOOLEAN(false)), skips));
      expression->SetAlias(name);
      return;
    }
    auto &arguments=
        expression->Cast<FunctionExpression>().GetArgumentsMutable();
    const auto &originals= original->Cast<FunctionExpression>().GetArguments();
    if (is_division(*original))
    {
      Conditions passes;
      passes.push_back(is_null(originals[0].GetExpression()));
      for (const auto &skip : skips)
        passes.push_back(skip->Copy());
      auto &divisor= arguments[1].GetExpressionMutable();
      divisor= call(NOTED, std::move(divisor),
                    any(compare_with_zero(
                            duckdb::ExpressionType::COMPARE_NOTEQUAL,
                            originals[1].GetExpression()),
                        passes));
    }
    else if (is_logarithm(*original))
    {
      if (arguments.size() != 1)
        m_refusal= "LOG() of two arguments";
      auto &number= arguments[0].GetExpressionMutable();
      number= call(NOTED, std::move(number),
                   any(compare_with_zero(
                           duckdb::ExpressionType::COMPARE_GREATERTHAN,
                           originals[0].GetExpression()),
                       skips));
    }
    else if (is_json_function(*original) && !arguments.empty())
    {
      duckdb::vector<ParsedPtr> document;
      document.push_back(originals[0].GetExpression().Copy());
      auto &json= arguments[0].GetExpressionMutable();
      json= call(NOTED, std::move(json),
                 any(duckdb::make_uniq<duckdb::CastExpression>(
                         LogicalType::BOOLEAN,
                         duckdb::make_uniq<FunctionExpression>(
                             Identifier(MARIADB_JSON_VALID),
                             std::move(document))),
                     skips));
    }
  }

  const StatementChecks &m_checks;
  std::string m_refusal;
};

class RecursionLimit
{
public:
  explicit RecursionLimit(uint64_t steps) : m_steps(steps) {}

  const std::string &refusal() const { return m_refusal; }

  void add(QueryNode &root)
  {
    std::vector<duckdb::CommonTableExpressionInfo *> found;
    auto visit= [&](QueryNode &node) {
      for (auto &cte : node.cte_map.map)
        if (cte.second->query_node &&
            cte.second->query_node->type == QueryNodeType::RECURSIVE_CTE_NODE)
          found.push_back(cte.second.get());
    };
    visit_nodes(root, visit);
    for (auto *cte : found)
      if (!limit(*cte))
        m_refusal= "a recursive CTE whose steps DuckDB cannot count";
  }

private:
  static bool names(const duckdb::TableRef &table, const Identifier &name)
  {
    if (table.type != duckdb::TableReferenceType::BASE_TABLE)
      return false;
    const auto &qualified=
        table.Cast<duckdb::BaseTableRef>().GetQualifiedName();
    return qualified.Schema().empty() && qualified.Name() == name;
  }

  static size_t count_names(duckdb::TableRef &table, const Identifier &name)
  {
    if (table.type == duckdb::TableReferenceType::JOIN)
    {
      auto &join= table.Cast<duckdb::JoinRef>();
      return count_names(*join.left, name) + count_names(*join.right, name);
    }
    return names(table, name);
  }

  static size_t count_names(QueryNode &root, const Identifier &name)
  {
    size_t count= 0;
    auto visit= [&](QueryNode &node) {
      if (node.type == QueryNodeType::SELECT_NODE &&
          node.Cast<SelectNode>().from_table)
        count+= count_names(*node.Cast<SelectNode>().from_table, name);
    };
    visit_nodes(root, visit);
    return count;
  }

  static duckdb::TableRef *find_kept(duckdb::TableRef &table,
                                     const Identifier &name)
  {
    if (names(table, name))
      return &table;
    if (table.type != duckdb::TableReferenceType::JOIN)
      return nullptr;
    auto &join= table.Cast<duckdb::JoinRef>();
    if (join.type != duckdb::JoinType::RIGHT)
      if (auto *found= find_kept(*join.left, name))
        return found;
    if (join.type != duckdb::JoinType::LEFT)
      return find_kept(*join.right, name);
    return nullptr;
  }

  static ParsedPtr number(int64_t value)
  {
    return duckdb::ConstantExpression::FromValue(duckdb::Value::BIGINT(value));
  }

  static bool start_steps(QueryNode &node)
  {
    if (node.type == QueryNodeType::SET_OPERATION_NODE)
    {
      auto &children= node.Cast<duckdb::SetOperationNode>().children;
      return node.Cast<duckdb::SetOperationNode>().setop_all &&
             std::all_of(children.begin(), children.end(),
                         [](const auto &child) { return start_steps(*child); });
    }
    if (node.type != QueryNodeType::SELECT_NODE)
      return false;
    auto step= number(0);
    step->SetAlias(Identifier(STEP_COLUMN));
    node.Cast<SelectNode>().select_list.push_back(std::move(step));
    return std::all_of(
        node.modifiers.begin(), node.modifiers.end(),
        [](const auto &modifier) {
          return modifier->type ==
                 duckdb::ResultModifierType::DISTINCT_MODIFIER;
        });
  }

  static bool reads_tables_only(const duckdb::TableRef &table)
  {
    if (table.type != duckdb::TableReferenceType::JOIN)
      return table.type == duckdb::TableReferenceType::BASE_TABLE;
    const auto &join= table.Cast<duckdb::JoinRef>();
    return reads_tables_only(*join.left) && reads_tables_only(*join.right);
  }

  static bool copies_values(const QueryNode &node)
  {
    if (node.type != QueryNodeType::SELECT_NODE)
      return false;
    const auto &select= node.Cast<SelectNode>();
    const auto &list= select.select_list;
    return select.from_table && reads_tables_only(*select.from_table) &&
           std::all_of(list.begin(), list.end(),
                       [](const ParsedPtr &expression) {
                         const auto type= expression->GetExpressionClass();
                         return type == ExpressionClass::COLUMN_REF ||
                                type == ExpressionClass::CONSTANT ||
                                type == ExpressionClass::STAR;
                       });
  }

  static bool sums_up(const SelectNode &select)
  {
    return !select.groups.group_expressions.empty() || select.having ||
           !select.modifiers.empty();
  }

  bool limit(duckdb::CommonTableExpressionInfo &cte)
  {
    auto &node= cte.query_node->Cast<duckdb::RecursiveCTENode>();
    const Identifier name= node.ctename;
    const size_t uses= count_names(*node.right, name);
    if (!uses && !count_names(*node.left, name))
      return true;
    if (!node.union_all && m_steps >= 1000 && copies_values(*node.right))
      return true;
    if (uses != 1 || count_names(*node.left, name) || !node.union_all ||
        !m_steps || node.right->type != QueryNodeType::SELECT_NODE)
      return false;
    auto &select= node.right->Cast<SelectNode>();
    auto *table=
        select.from_table ? find_kept(*select.from_table, name) : nullptr;
    if (!table || sums_up(select) || !start_steps(*node.left))
      return false;

    const Identifier alias= table->alias.empty() ? name : table->alias;
    auto step= [&]() {
      return duckdb::make_uniq<duckdb::ColumnRefExpression>(
          Identifier(STEP_COLUMN), alias);
    };
    duckdb::vector<ParsedPtr> arguments;
    arguments.push_back(step());
    arguments.push_back(number((int64_t) m_steps));
    select.select_list.push_back(duckdb::make_uniq<FunctionExpression>(
        Identifier(NEXT_STEP), std::move(arguments)));
    ParsedPtr is_allowed= duckdb::make_uniq<duckdb::ComparisonExpression>(
        duckdb::ExpressionType::COMPARE_LESSTHAN, step(),
        number((int64_t) m_steps));
    if (select.where_clause)
      select.where_clause= duckdb::make_uniq<duckdb::ConjunctionExpression>(
          duckdb::ExpressionType::CONJUNCTION_AND, std::move(is_allowed),
          std::move(select.where_clause));
    else
      select.where_clause= std::move(is_allowed);
    hide_steps(cte, name);
    return true;
  }

  static void hide_steps(duckdb::CommonTableExpressionInfo &cte,
                         const Identifier &name)
  {
    auto inner= duckdb::make_uniq<duckdb::CommonTableExpressionInfo>();
    auto &node= cte.query_node->Cast<duckdb::RecursiveCTENode>();
    if (!node.aliases.empty())
      node.aliases.push_back(Identifier(STEP_COLUMN));
    inner->aliases= node.aliases;
    inner->query_node= std::move(cte.query_node);
    auto outer= duckdb::make_uniq<SelectNode>();
    outer->cte_map.map.insert(name, std::move(inner));
    auto star= duckdb::make_uniq<duckdb::StarExpression>();
    star->ExcludeListMutable().insert(
        duckdb::QualifiedColumnName(Identifier(STEP_COLUMN)));
    outer->select_list.push_back(std::move(star));
    auto table= duckdb::make_uniq<duckdb::BaseTableRef>();
    table->SetTable(name);
    outer->from_table= std::move(table);
    cte.query_node= std::move(outer);
  }

  const uint64_t m_steps;
  std::string m_refusal;
};

struct RecursionState : public duckdb::ClientContextState
{
  std::atomic<bool> limit_reached{false};
};

const char *const RECURSION_STATE= "mariadb_recursion";

struct NotedWarning : public duckdb::ClientContextState
{
  std::atomic<bool> noted{false};
  std::atomic<uint64_t> changes{0}, rows{0};
};

const char *const NOTED_WARNING= "mariadb_noted_warning";

void next_step(duckdb::DataChunk &args, duckdb::ExpressionState &state,
               duckdb::Vector &result)
{
  bool reached= false;
  duckdb::BinaryExecutor::Execute<int64_t, int64_t, int64_t>(
      args.data[0], args.data[1], result, args.size(),
      [&](int64_t step, int64_t last) {
        reached|= step + 1 >= last;
        return step + 1;
      });
  if (reached)
    state.GetContext()
        .registered_state->GetOrCreate<RecursionState>(RECURSION_STATE)
        ->limit_reached= true;
}

void resolve_checked(duckdb::ResolveScalarFunctionTypesInput &input)
{
  auto &function= input.GetBoundFunction();
  const auto type= input.GetArgumentType(0);
  if (function.GetName() == Identifier(CHECKED_DIVISOR) && !type.IsNumeric() &&
      type.id() != duckdb::LogicalTypeId::SQLNULL)
    throw duckdb::BinderException("a divisor that is no number");
  function.GetArguments()[0]= type;
  function.SetReturnType(type);
}

template <typename CHECK>
void check_rows(duckdb::DataChunk &args, CHECK &&check)
{
  duckdb::UnifiedVectorFormat passes;
  args.data[1].ToUnifiedFormat(passes);
  const auto *is_passed= duckdb::UnifiedVectorFormat::GetData<bool>(passes);
  for (duckdb::idx_t row= 0; row < args.size(); row++)
    if (!is_passed[passes.sel->get_index(row)])
      check(row);
}

void checked_divisor(duckdb::DataChunk &args, duckdb::ExpressionState &,
                     duckdb::Vector &result)
{
  duckdb::Vector numbers(LogicalType::DOUBLE);
  duckdb::VectorOperations::DefaultCast(args.data[0], numbers, args.size());
  duckdb::UnifiedVectorFormat divisor;
  numbers.ToUnifiedFormat(divisor);
  const auto *values= duckdb::UnifiedVectorFormat::GetData<double>(divisor);
  check_rows(args, [&](duckdb::idx_t row) {
    const auto place= divisor.sel->get_index(row);
    if (divisor.validity.RowIsValid(place) && values[place] == 0)
      throw duckdb::InvalidInputException(MARIADB_DIVISION_BY_ZERO);
  });
  result.Reference(args.data[0]);
}

void checked_date(duckdb::DataChunk &args, duckdb::ExpressionState &,
                  duckdb::Vector &result)
{
  duckdb::UnifiedVectorFormat dates;
  args.data[0].ToUnifiedFormat(dates);
  check_rows(args, [&](duckdb::idx_t row) {
    if (!dates.validity.RowIsValid(dates.sel->get_index(row)))
      throw duckdb::InvalidInputException(MARIADB_DATE_OVERFLOW);
  });
  result.Reference(args.data[0]);
}

template <bool OF_NULL>
void noted(duckdb::DataChunk &args, duckdb::ExpressionState &state,
           duckdb::Vector &result)
{
  duckdb::UnifiedVectorFormat values, passes;
  args.data[0].ToUnifiedFormat(values);
  args.data[1].ToUnifiedFormat(passes);
  const auto *is_passed= duckdb::UnifiedVectorFormat::GetData<bool>(passes);
  bool found= false;
  for (duckdb::idx_t row= 0; row < args.size(); row++)
  {
    const auto place= passes.sel->get_index(row);
    found|= passes.validity.RowIsValid(place) && !is_passed[place] &&
            (!OF_NULL ||
             !values.validity.RowIsValid(values.sel->get_index(row)));
  }
  if (found)
    note_warning(state.GetContext());
  result.Reference(args.data[0]);
}

template <bool IS_SIGNED>
void noted_range(duckdb::DataChunk &args, duckdb::ExpressionState &state,
                 duckdb::Vector &result)
{
  duckdb::UnifiedVectorFormat values, passes;
  args.data[0].ToUnifiedFormat(values);
  args.data[1].ToUnifiedFormat(passes);
  const auto *is_passed= duckdb::UnifiedVectorFormat::GetData<bool>(passes);
  auto look_for= [&](auto is_out) {
    bool found= false;
    for (duckdb::idx_t row= 0; row < args.size(); row++)
    {
      const auto place= values.sel->get_index(row),
                 pass= passes.sel->get_index(row);
      found|= values.validity.RowIsValid(place) && is_out(place) &&
              passes.validity.RowIsValid(pass) && !is_passed[pass];
    }
    if (found)
      note_warning(state.GetContext());
  };
  const auto &type= args.data[0].GetType();
  if (type.id() == duckdb::LogicalTypeId::DOUBLE)
  {
    const auto *numbers= duckdb::UnifiedVectorFormat::GetData<double>(values);
    look_for([&](size_t place) { return !std::isfinite(numbers[place]); });
  }
  else if (type.id() == duckdb::LogicalTypeId::FLOAT)
  {
    const auto *numbers= duckdb::UnifiedVectorFormat::GetData<float>(values);
    look_for([&](size_t place) { return !std::isfinite(numbers[place]); });
  }
  else if (type.id() == duckdb::LogicalTypeId::HUGEINT)
  {
    using duckdb::hugeint_t;
    using duckdb::Hugeint;
    using duckdb::NumericLimits;
    const auto *numbers= duckdb::UnifiedVectorFormat::GetData<hugeint_t>(values);
    const hugeint_t low= Hugeint::Convert(NumericLimits<int64_t>::Minimum()),
                    high= IS_SIGNED
                              ? Hugeint::Convert(NumericLimits<int64_t>::Maximum())
                              : Hugeint::Convert(
                                    NumericLimits<uint64_t>::Maximum());
    look_for([&](size_t place) {
      return numbers[place] < low || numbers[place] > high;
    });
  }
  result.Reference(args.data[0]);
}

void resolve_differs(duckdb::ResolveScalarFunctionTypesInput &input)
{
  auto &arguments= input.GetBoundFunction().GetArguments();
  arguments[0]= arguments[1]= input.GetArgumentType(0);
}

void differs(duckdb::DataChunk &args, duckdb::ExpressionState &,
             duckdb::Vector &result)
{
  duckdb::VectorOperations::DistinctFrom(args.data[0], args.data[1], result,
                                         args.size());
}

void takes(duckdb::DataChunk &args, duckdb::ExpressionState &state,
           duckdb::Vector &result)
{
  auto &context= state.GetContext();
  duckdb::UnifiedVectorFormat changes, misfits;
  args.data[0].ToUnifiedFormat(changes);
  args.data[1].ToUnifiedFormat(misfits);
  auto is_true= [](const duckdb::UnifiedVectorFormat &format,
                   duckdb::idx_t row) {
    const auto place= format.sel->get_index(row);
    return format.validity.RowIsValid(place) &&
           duckdb::UnifiedVectorFormat::GetData<bool>(format)[place];
  };
  result.SetVectorType(duckdb::VectorType::FLAT_VECTOR);
  auto *taken= duckdb::FlatVector::GetDataMutable<bool>(result);
  uint64_t taken_rows= 0;
  bool misfit= false;
  for (duckdb::idx_t row= 0; row < args.size(); row++)
  {
    const bool is_misfit= is_true(misfits, row);
    misfit|= is_misfit;
    taken[row]= !is_misfit && is_true(changes, row);
    taken_rows+= taken[row];
  }
  auto counts= context.registered_state->GetOrCreate<NotedWarning>(NOTED_WARNING);
  counts->rows+= args.size();
  counts->changes+= taken_rows;
  if (misfit)
    note_warning(context);
}

bool is_exact(const LogicalType &type)
{
  return type.IsIntegral() || type.id() == duckdb::LogicalTypeId::DECIMAL;
}

uint8_t scale_of(const LogicalType &type)
{
  return type.id() == duckdb::LogicalTypeId::DECIMAL
             ? duckdb::DecimalType::GetScale(type)
             : 0;
}

void resolve_store(duckdb::ResolveScalarFunctionTypesInput &input)
{
  auto &function= input.GetBoundFunction();
  const auto column= input.GetArgumentType(0), value= input.GetArgumentType(1);
  const bool is_number= is_exact(column) && is_exact(value) && column != value;
  if (is_number && scale_of(column) != scale_of(value))
    throw duckdb::BinderException("a number with another scale");
  function.GetArguments()[0]= column;
  function.GetArguments()[1]= is_number ? value : column;
  function.SetReturnType(column);
}

struct StoredCounts
{
  uint64_t changes= 0;
  bool misfit= false;
};

template <typename T>
bool take_hugeint(duckdb::hugeint_t number, T &result)
{
  if constexpr (std::is_same_v<T, duckdb::hugeint_t>)
    result= number;
  else
    return duckdb::Hugeint::TryCast(number, result);
  return true;
}

template <typename COLUMN, typename VALUE>
void store_numbers(duckdb::DataChunk &args, duckdb::Vector &result,
                   StoredCounts &counts)
{
  const auto &type= result.GetType();
  duckdb::hugeint_t low, high;
  if (type.id() == duckdb::LogicalTypeId::DECIMAL)
  {
    high= duckdb::Hugeint::POWERS_OF_TEN[duckdb::DecimalType::GetWidth(type)] -
          duckdb::hugeint_t(1);
    low= -high;
  }
  else if constexpr (!std::is_same_v<COLUMN, duckdb::hugeint_t>)
  {
    low= duckdb::Hugeint::Convert(duckdb::NumericLimits<COLUMN>::Minimum());
    high= duckdb::Hugeint::Convert(duckdb::NumericLimits<COLUMN>::Maximum());
  }
  /* All values fit if the wider limits do not fit into the type of the value */
  VALUE least= duckdb::NumericLimits<VALUE>::Minimum(),
        most= duckdb::NumericLimits<VALUE>::Maximum(), limit;
  if (take_hugeint(low, limit))
    least= limit;
  if (take_hugeint(high, limit))
    most= limit;

  duckdb::UnifiedVectorFormat olds, news;
  args.data[0].ToUnifiedFormat(olds);
  args.data[1].ToUnifiedFormat(news);
  const auto *old_values= duckdb::UnifiedVectorFormat::GetData<COLUMN>(olds);
  const auto *new_values= duckdb::UnifiedVectorFormat::GetData<VALUE>(news);
  if constexpr (std::is_integral_v<COLUMN> && std::is_integral_v<VALUE>)
    if (olds.validity.CannotHaveNull() && news.validity.CannotHaveNull() &&
        args.data[1].GetVectorType() == duckdb::VectorType::FLAT_VECTOR)
    {
      COLUMN *target= nullptr;
      if constexpr (!std::is_same_v<COLUMN, VALUE>)
      {
        result.SetVectorType(duckdb::VectorType::FLAT_VECTOR);
        target= duckdb::FlatVector::GetDataMutable<COLUMN>(result);
      }
      uint64_t changes= 0, misfits= 0;
      for (duckdb::idx_t row= 0; row < args.size(); row++)
      {
        const auto value= new_values[row];
        if constexpr (!std::is_same_v<COLUMN, VALUE>)
          target[row]= (COLUMN) value;
        changes+= (COLUMN) value != old_values[olds.sel->get_index(row)];
        misfits+= (value < least) | (value > most);
      }
      if (!misfits)
      {
        counts.changes= changes;
        if constexpr (std::is_same_v<COLUMN, VALUE>)
          result.Reinterpret(args.data[1]);
        return;
      }
    }
  result.SetVectorType(duckdb::VectorType::FLAT_VECTOR);
  auto *stored= duckdb::FlatVector::GetDataMutable<COLUMN>(result);
  auto &validity= duckdb::FlatVector::ValidityMutable(result);
  for (duckdb::idx_t row= 0; row < args.size(); row++)
  {
    const auto from= olds.sel->get_index(row), to= news.sel->get_index(row);
    const bool was_null= !olds.validity.RowIsValid(from);
    if (!news.validity.RowIsValid(to))
    {
      validity.SetInvalid(row);
      counts.changes+= !was_null;
      continue;
    }
    if (new_values[to] < least || new_values[to] > most)
    {
      counts.misfit= true;
      if (was_null)
        validity.SetInvalid(row);
      else
        stored[row]= old_values[from];
      continue;
    }
    if constexpr (std::is_same_v<VALUE, duckdb::hugeint_t>)
      take_hugeint(new_values[to], stored[row]);
    else
      stored[row]= (COLUMN) new_values[to];
    counts.changes+= was_null || stored[row] != old_values[from];
  }
}

template <typename COLUMN>
void store_numbers(duckdb::DataChunk &args, duckdb::Vector &result,
                   StoredCounts &counts)
{
  switch (args.data[1].GetType().InternalType())
  {
  case duckdb::PhysicalType::INT16:
    return store_numbers<COLUMN, int16_t>(args, result, counts);
  case duckdb::PhysicalType::INT32:
    return store_numbers<COLUMN, int32_t>(args, result, counts);
  case duckdb::PhysicalType::INT64:
    return store_numbers<COLUMN, int64_t>(args, result, counts);
  case duckdb::PhysicalType::INT128:
    return store_numbers<COLUMN, duckdb::hugeint_t>(args, result, counts);
  default:
    throw duckdb::InternalException("mariadb_store() of another type");
  }
}

/** Whether a text is too long, a time has too many digits or a NULL is new */
bool passes_limit(duckdb::Vector &values, size_t count, int64_t limit)
{
  duckdb::UnifiedVectorFormat format;
  values.ToUnifiedFormat(format);
  const bool allows_null= limit >= 0;
  limit= std::abs(limit);
  const auto &type= values.GetType();
  const bool is_text= type.InternalType() == duckdb::PhysicalType::VARCHAR,
             is_time= type.InternalType() == duckdb::PhysicalType::INT64 &&
                      type.IsTemporal();
  for (size_t row= 0; row < count; row++)
  {
    const auto place= format.sel->get_index(row);
    if (!format.validity.RowIsValid(place))
    {
      if (!allows_null)
        return true;
      continue;
    }
    if (is_text)
    {
      const auto &text=
          duckdb::UnifiedVectorFormat::GetData<duckdb::string_t>(format)[place];
      if (text.GetSize() > (uint64_t) limit &&
          std::count_if(text.GetData(), text.GetData() + text.GetSize(),
                        [](char c) { return (c & 0xC0) != 0x80; }) > limit)
        return true;
    }
    else if (is_time &&
             duckdb::UnifiedVectorFormat::GetData<int64_t>(format)[place] %
                     limit)
      return true;
  }
  return false;
}

void store(duckdb::DataChunk &args, duckdb::ExpressionState &state,
           duckdb::Vector &result)
{
  auto &context= state.GetContext();
  StoredCounts stored;
  if (args.ColumnCount() > 2)
    stored.misfit= passes_limit(args.data[1], args.size(),
                                args.data[2].GetValue(0).GetValue<int64_t>());
  if (args.data[0].GetType() == args.data[1].GetType())
  {
    stored.changes= duckdb::VectorOperations::DistinctFrom(
        args.data[0], args.data[1], nullptr, args.size(), nullptr, nullptr);
    result.Reference(args.data[1]);
  }
  else
    switch (result.GetType().InternalType())
    {
#define STORE_AS(PHYSICAL, TYPE)                                               \
  case duckdb::PhysicalType::PHYSICAL:                                         \
    store_numbers<TYPE>(args, result, stored);                                 \
    break
      STORE_AS(INT8, int8_t);
      STORE_AS(UINT8, uint8_t);
      STORE_AS(INT16, int16_t);
      STORE_AS(UINT16, uint16_t);
      STORE_AS(INT32, int32_t);
      STORE_AS(UINT32, uint32_t);
      STORE_AS(INT64, int64_t);
      STORE_AS(UINT64, uint64_t);
      STORE_AS(INT128, duckdb::hugeint_t);
#undef STORE_AS
    default:
      throw duckdb::InternalException("mariadb_store() of another type");
    }
  auto counts= context.registered_state->GetOrCreate<NotedWarning>(NOTED_WARNING);
  counts->rows+= args.size();
  counts->changes+= stored.changes;
  if (stored.misfit)
    note_warning(context);
}

void change(duckdb::DataChunk &args, duckdb::ExpressionState &state,
            duckdb::Vector &result)
{
  auto count= [&](duckdb::Vector &conditions) {
    duckdb::UnifiedVectorFormat format;
    conditions.ToUnifiedFormat(format);
    const auto *values= duckdb::UnifiedVectorFormat::GetData<bool>(format);
    uint64_t found= 0;
    for (duckdb::idx_t row= 0; row < args.size(); row++)
    {
      const auto place= format.sel->get_index(row);
      found+= format.validity.RowIsValid(place) && values[place];
    }
    return found;
  };
  auto &context= state.GetContext();
  context.registered_state->GetOrCreate<NotedWarning>(NOTED_WARNING)->changes+=
      count(args.data[1]);
  if (count(args.data[2]))
    note_warning(context);
  result.Reference(args.data[0]);
}

} // namespace

std::string check_mariadb_statement(duckdb::SelectStatement &statement,
                                    const StatementChecks &checks)
{
  if (checks.notes)
  {
    WarningNotes notes(checks);
    notes.add(statement.node->Cast<SelectNode>());
    if (!notes.refusal().empty())
      return notes.refusal();
  }
  StrictChecks strict(checks);
  if (!checks.notes && (checks.division || checks.dates))
    strict.add(*statement.node);
  if (!strict.refusal().empty())
    return strict.refusal();
  RecursionLimit recursion(checks.recursive_steps);
  recursion.add(*statement.node);
  return recursion.refusal();
}

bool take_recursion_limit_reached(duckdb::ClientContext &context)
{
  auto state= context.registered_state->Get<RecursionState>(RECURSION_STATE);
  return state && state->limit_reached.exchange(false);
}

void note_warning(duckdb::ClientContext &context)
{
  context.registered_state->GetOrCreate<NotedWarning>(NOTED_WARNING)->noted=
      true;
}

bool take_noted_warning(duckdb::ClientContext &context)
{
  auto state= context.registered_state->Get<NotedWarning>(NOTED_WARNING);
  return state && state->noted.exchange(false);
}

uint64_t take_counted_rows(duckdb::ClientContext &context)
{
  auto state= context.registered_state->Get<NotedWarning>(NOTED_WARNING);
  return state ? state->rows.exchange(0) : 0;
}

uint64_t take_counted_changes(duckdb::ClientContext &context)
{
  auto state= context.registered_state->Get<NotedWarning>(NOTED_WARNING);
  return state ? state->changes.exchange(0) : 0;
}

void register_mariadb_checks(duckdb::DatabaseInstance &db)
{
  auto &catalog= duckdb::Catalog::GetSystemCatalog(db);
  auto transaction= duckdb::CatalogTransaction::GetSystemTransaction(db);
  auto add= [&](const char *name, duckdb::scalar_function_t function,
                size_t conditions= 1, bool function_counts= false) {
    duckdb::vector<LogicalType> arguments(conditions + 1, LogicalType::BOOLEAN);
    arguments[0]= LogicalType::ANY;
    duckdb::ScalarFunction checked(std::move(arguments), LogicalType::ANY,
                                   std::move(function));
    checked.SetResolveTypesCallback(resolve_checked);
    checked.SetNullHandling(duckdb::FunctionNullHandling::SPECIAL_HANDLING);
    checked.SetFallible();
    /* It counts rows, so DuckDB must not calculate it once for all of them */
    if (function_counts)
      checked.SetVolatile();
    duckdb::ScalarFunctionSet set{Identifier(name)};
    set.AddFunction(std::move(checked));
    duckdb::CreateScalarFunctionInfo info(std::move(set));
    info.on_conflict= duckdb::OnCreateConflict::REPLACE_ON_CONFLICT;
    catalog.CreateFunction(transaction, info);
  };
  add(CHECKED_DIVISOR, checked_divisor);
  add(CHECKED_DATE, checked_date);
  add(NOTED, noted<false>);
  add(NOTED_NULL, noted<true>);
  add(NOTED_RANGE, noted_range<false>);
  add(NOTED_SIGNED_RANGE, noted_range<true>);
  add(MARIADB_CHANGE, change, 2, true);
  {
    duckdb::ScalarFunctionSet set{Identifier(MARIADB_BYTES)};
    for (const auto &type : {LogicalType::VARCHAR, LogicalType::BLOB})
      set.AddFunction(duckdb::ScalarFunction(
          {type}, LogicalType::BLOB,
          [](duckdb::DataChunk &args, duckdb::ExpressionState &,
             duckdb::Vector &result) { result.Reinterpret(args.data[0]); }));
    duckdb::CreateScalarFunctionInfo info(std::move(set));
    info.on_conflict= duckdb::OnCreateConflict::REPLACE_ON_CONFLICT;
    catalog.CreateFunction(transaction, info);
  }
  {
    duckdb::ScalarFunctionSet set{Identifier(MARIADB_STORE)};
    for (const bool has_limit : {false, true})
    {
      duckdb::vector<LogicalType> arguments(2, LogicalType::ANY);
      if (has_limit)
        arguments.push_back(LogicalType::BIGINT);
      duckdb::ScalarFunction storing(std::move(arguments), LogicalType::ANY,
                                     store);
      storing.SetResolveTypesCallback(resolve_store);
      storing.SetNullHandling(duckdb::FunctionNullHandling::SPECIAL_HANDLING);
      storing.SetVolatile();
      set.AddFunction(std::move(storing));
    }
    duckdb::CreateScalarFunctionInfo info(std::move(set));
    info.on_conflict= duckdb::OnCreateConflict::REPLACE_ON_CONFLICT;
    catalog.CreateFunction(transaction, info);
  }
  {
    duckdb::ScalarFunction taking({LogicalType::BOOLEAN, LogicalType::BOOLEAN},
                                  LogicalType::BOOLEAN, takes);
    taking.SetNullHandling(duckdb::FunctionNullHandling::SPECIAL_HANDLING);
    taking.SetVolatile();
    duckdb::ScalarFunctionSet set{Identifier(MARIADB_TAKES)};
    set.AddFunction(std::move(taking));
    duckdb::CreateScalarFunctionInfo info(std::move(set));
    info.on_conflict= duckdb::OnCreateConflict::REPLACE_ON_CONFLICT;
    catalog.CreateFunction(transaction, info);
  }
  {
    duckdb::ScalarFunction compared({LogicalType::ANY, LogicalType::ANY},
                                    LogicalType::BOOLEAN, differs);
    compared.SetResolveTypesCallback(resolve_differs);
    compared.SetNullHandling(duckdb::FunctionNullHandling::SPECIAL_HANDLING);
    duckdb::ScalarFunctionSet set{Identifier(MARIADB_DIFFERS)};
    set.AddFunction(std::move(compared));
    duckdb::CreateScalarFunctionInfo info(std::move(set));
    info.on_conflict= duckdb::OnCreateConflict::REPLACE_ON_CONFLICT;
    catalog.CreateFunction(transaction, info);
  }
  duckdb::ScalarFunctionSet steps{Identifier(NEXT_STEP)};
  steps.AddFunction(
      duckdb::ScalarFunction({LogicalType::BIGINT, LogicalType::BIGINT},
                             LogicalType::BIGINT, next_step));
  duckdb::CreateScalarFunctionInfo info(std::move(steps));
  info.on_conflict= duckdb::OnCreateConflict::REPLACE_ON_CONFLICT;
  catalog.CreateFunction(transaction, info);
}

} // namespace myduck
