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
#include "duckdb_mariadb_round.h"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/common/vector/unified_vector_format.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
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
#include <cstdlib>

namespace myduck
{

using duckdb::FunctionExpression;
using duckdb::LogicalType;

namespace
{

const char *const CHECKED_DIVISOR= "mariadb_checked_divisor";
const char *const CHECKED_DATE= "mariadb_checked_date";
const char *const NEXT_STEP= "mariadb_next_step";
const char *const STEP_COLUMN= "mariadb recursion step";

bool is_function(const ParsedExpression &expression,
                 std::initializer_list<const char *> names)
{
  if (expression.GetExpressionClass() != ExpressionClass::FUNCTION)
    return false;
  const auto &name= expression.Cast<FunctionExpression>().FunctionName();
  return std::any_of(names.begin(), names.end(), [&](const char *other) {
    return name == Identifier(other);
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

} // namespace

std::string check_mariadb_statement(duckdb::SelectStatement &statement,
                                    const StatementChecks &checks)
{
  StrictChecks strict(checks);
  if (checks.division || checks.dates)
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

void register_mariadb_checks(duckdb::DatabaseInstance &db)
{
  auto &catalog= duckdb::Catalog::GetSystemCatalog(db);
  auto transaction= duckdb::CatalogTransaction::GetSystemTransaction(db);
  auto add= [&](const char *name, duckdb::scalar_function_t function) {
    duckdb::ScalarFunction checked({LogicalType::ANY, LogicalType::BOOLEAN},
                                   LogicalType::ANY, std::move(function));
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
  duckdb::ScalarFunctionSet steps{Identifier(NEXT_STEP)};
  steps.AddFunction(
      duckdb::ScalarFunction({LogicalType::BIGINT, LogicalType::BIGINT},
                             LogicalType::BIGINT, next_step));
  duckdb::CreateScalarFunctionInfo info(std::move(steps));
  info.on_conflict= duckdb::OnCreateConflict::REPLACE_ON_CONFLICT;
  catalog.CreateFunction(transaction, info);
}

} // namespace myduck
