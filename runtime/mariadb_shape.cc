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
#include "mariadb_shape.h"

#include "duckdb.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/common/vector_operations/binary_executor.hpp"
#include "duckdb/parser/expression/between_expression.hpp"
#include "duckdb/parser/expression/case_expression.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/comparison_expression.hpp"
#include "duckdb/parser/expression/conjunction_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/operator_expression.hpp"
#include "duckdb/parser/expression/star_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/expression/window_expression.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/query_node/recursive_cte_node.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/query_node/set_operation_node.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/tableref/joinref.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <functional>

namespace myduck
{

namespace
{

using duckdb::ExpressionClass;
using duckdb::Identifier;
using duckdb::ParsedExpression;
using duckdb::ParsedExpressionIterator;
using duckdb::QueryNode;
using duckdb::QueryNodeType;
using duckdb::SelectNode;
using ParsedPtr= duckdb::unique_ptr<ParsedExpression>;

const char *const NEXT_STEP= "mariadb_next_step";
const char *const STEP_COLUMN= "mariadb recursion step";
const char *const RECURSION_STATE= "mariadb_recursion";

template <typename VISITOR>
void visit_subqueries(ParsedExpression &expression, VISITOR &visit)
{
  if (expression.GetExpressionClass() == ExpressionClass::SUBQUERY)
    visit(expression.Cast<duckdb::SubqueryExpression>());
  ParsedExpressionIterator::EnumerateChildren(
      expression, [&](ParsedExpression &child) {
        visit_subqueries(child, visit);
      });
}

template <typename EXPRESSION>
void visit_expressions(SelectNode &select, EXPRESSION &&visit)
{
  for (auto &expression : select.select_list)
    visit(expression);
  for (auto &group : select.groups.group_expressions)
    visit(group);
  for (auto *condition :
       {&select.where_clause, &select.having, &select.qualify})
    if (*condition)
      visit(*condition);
  ParsedExpressionIterator::EnumerateQueryNodeModifiers(
      select, [&](ParsedPtr &key) { visit(key); });
}

template <typename EXPRESSION, typename DERIVED>
void visit_tables(duckdb::TableRef &table, EXPRESSION &&expression,
                  DERIVED &&derived)
{
  if (table.type == duckdb::TableReferenceType::SUBQUERY)
    derived(table.Cast<duckdb::SubqueryRef>());
  if (table.type != duckdb::TableReferenceType::JOIN)
    return;
  auto &join= table.Cast<duckdb::JoinRef>();
  if (join.condition)
    expression(join.condition);
  visit_tables(*join.left, expression, derived);
  visit_tables(*join.right, expression, derived);
}

template <typename VISITOR>
void visit_nodes(QueryNode &node, VISITOR &visit)
{
  visit(node);
  for (auto &cte : node.cte_map.map)
    if (cte.second->query_node)
      visit_nodes(*cte.second->query_node, visit);
  if (node.type == QueryNodeType::SET_OPERATION_NODE)
    for (auto &child : node.Cast<duckdb::SetOperationNode>().children)
      visit_nodes(*child, visit);
  if (node.type == QueryNodeType::RECURSIVE_CTE_NODE)
  {
    auto &recursive= node.Cast<duckdb::RecursiveCTENode>();
    visit_nodes(*recursive.left, visit);
    visit_nodes(*recursive.right, visit);
  }
  if (node.type != QueryNodeType::SELECT_NODE)
    return;
  auto &select= node.Cast<SelectNode>();
  auto visit_subquery= [&](duckdb::SubqueryExpression &subquery) {
    visit_nodes(*subquery.SubqueryMutable()->node, visit);
  };
  auto visit_expression= [&](ParsedPtr &expression) {
    visit_subqueries(*expression, visit_subquery);
  };
  visit_expressions(select, visit_expression);
  if (select.from_table)
    visit_tables(*select.from_table, visit_expression,
                 [&](duckdb::SubqueryRef &derived) {
                   visit_nodes(*derived.subquery->node, visit);
                 });
}

class DatetimeRewrite
{
public:
  explicit DatetimeRewrite(const std::set<std::string> &texts)
      : m_texts(texts)
  {
  }

  bool complete() const { return m_found.size() == m_texts.size(); }

  void expression(ParsedExpression &expression)
  {
    using duckdb::ExpressionType;
    if (expression.GetExpressionClass() == ExpressionClass::COMPARISON)
    {
      auto &comparison= expression.Cast<duckdb::ComparisonExpression>();
      const ExpressionType type= expression.GetExpressionType();
      constant(comparison.RightMutable(), type);
      constant(comparison.LeftMutable(),
               duckdb::FlipComparisonExpression(type));
    }
    else if (expression.GetExpressionClass() == ExpressionClass::BETWEEN)
    {
      auto &between= expression.Cast<duckdb::BetweenExpression>();
      constant(between.LowerBoundMutable(),
               ExpressionType::COMPARE_GREATERTHANOREQUALTO);
      constant(between.UpperBoundMutable(),
               ExpressionType::COMPARE_LESSTHANOREQUALTO);
    }
    else if (expression.GetExpressionType() == ExpressionType::COMPARE_IN ||
             expression.GetExpressionType() == ExpressionType::COMPARE_NOT_IN)
    {
      auto &children=
          expression.Cast<duckdb::OperatorExpression>().GetChildrenMutable();
      for (size_t i= 1; i < children.size(); i++)
        constant(children[i], ExpressionType::COMPARE_EQUAL);
    }
    ParsedExpressionIterator::EnumerateChildren(
        expression,
        [&](ParsedExpression &child) { this->expression(child); });
  }

private:
  void constant(ParsedPtr &side, duckdb::ExpressionType type)
  {
    using duckdb::ExpressionType;
    if (side->GetExpressionClass() != ExpressionClass::CONSTANT)
      return;
    const auto &literal=
        side->Cast<duckdb::ConstantExpression>().GetLiteral();
    if (literal.kind != duckdb::LiteralKind::STRING ||
        !m_texts.count(literal.text))
      return;
    m_found.insert(literal.text);
    if (type == ExpressionType::COMPARE_LESSTHANOREQUALTO ||
        type == ExpressionType::COMPARE_GREATERTHAN)
      return;
    if (type == ExpressionType::COMPARE_LESSTHAN ||
        type == ExpressionType::COMPARE_GREATERTHANOREQUALTO)
    {
      auto day= duckdb::Value(literal.text.substr(0, 10))
                    .DefaultCastAs(duckdb::LogicalType::DATE)
                    .GetValue<duckdb::date_t>();
      day.days++;
      side= duckdb::ConstantExpression::String(
          duckdb::Value::DATE(day).ToString());
    }
    else
      side= duckdb::ConstantExpression::FromValue(
          duckdb::Value(literal.text)
              .DefaultCastAs(duckdb::LogicalType::TIMESTAMP));
  }

  const std::set<std::string> &m_texts;
  std::set<std::string> m_found;
};

ParsedPtr number(int64_t value)
{
  return duckdb::ConstantExpression::FromValue(duckdb::Value::BIGINT(value));
}

class NameResolver
{
public:
  explicit NameResolver(const ResultShape &shape) : m_shape(shape) {}

  const std::string &refusal() const { return m_refusal; }

  void resolve(QueryNode &node)
  {
    collect(node);
    if (m_windows)
      for (auto *select : m_selects)
        name_window_keys(*select);
    if (!m_merged_joins || !m_stars)
      return;
    std::vector<SelectNode *> results;
    collect_results(node, results);
    if (results.size() == m_shape.selects.size())
      for (size_t i= 0; i < results.size(); i++)
        expand_star(*results[i], m_shape.selects[i]);
    check(node, true);
  }

private:
  static bool is_star(const ParsedPtr &expression)
  {
    return expression->GetExpressionClass() == ExpressionClass::STAR;
  }

  static bool has_star(const SelectNode &select)
  {
    return std::any_of(select.select_list.begin(), select.select_list.end(),
                       is_star);
  }

  static bool merges_columns(const duckdb::TableRef &table)
  {
    if (table.type != duckdb::TableReferenceType::JOIN)
      return false;
    const auto &join= table.Cast<duckdb::JoinRef>();
    return !join.using_columns.empty() ||
           join.ref_type == duckdb::JoinRefType::NATURAL ||
           merges_columns(*join.left) || merges_columns(*join.right);
  }

  void collect(QueryNode &root)
  {
    std::function<void(const ParsedExpression &)> find_window=
        [&](const ParsedExpression &expression) {
          m_windows|=
              expression.GetExpressionClass() == ExpressionClass::WINDOW;
          ParsedExpressionIterator::EnumerateChildren(expression, find_window);
        };
    auto visit= [&](QueryNode &node) {
      if (node.type != QueryNodeType::SELECT_NODE)
        return;
      auto &select= node.Cast<SelectNode>();
      m_selects.push_back(&select);
      m_stars+= std::count_if(select.select_list.begin(),
                              select.select_list.end(), is_star);
      m_merged_joins|= select.from_table && merges_columns(*select.from_table);
      visit_expressions(
          select, [&](ParsedPtr &expression) { find_window(*expression); });
    };
    visit_nodes(root, visit);
  }

  static bool has_window(const ParsedExpression &expression)
  {
    bool found= expression.GetExpressionClass() == ExpressionClass::WINDOW;
    ParsedExpressionIterator::EnumerateChildren(
        expression, [&](const ParsedExpression &child) {
          found= found || has_window(child);
        });
    return found;
  }

  static const ParsedExpression *selected_as(const SelectNode &select,
                                             const Identifier &name)
  {
    const ParsedExpression *column= nullptr;
    for (const auto &expression : select.select_list)
    {
      if (expression->HasAlias() && expression->GetAlias() == name)
        return expression.get();
      if (!expression->HasAlias() &&
          expression->GetExpressionClass() == ExpressionClass::COLUMN_REF &&
          expression->Cast<duckdb::ColumnRefExpression>().GetColumnName() ==
              name)
        column= expression.get();
    }
    return column;
  }

  static void name_window_keys(SelectNode &select)
  {
    std::vector<std::pair<ParsedPtr *, ParsedPtr>> keys;
    std::function<void(ParsedPtr &)> find= [&](ParsedPtr &expression) {
      if (expression->GetExpressionClass() == ExpressionClass::WINDOW)
        for (auto &order :
             expression->Cast<duckdb::WindowExpression>().OrderByMutable())
        {
          auto &key= order.expression;
          if (key->GetExpressionClass() != ExpressionClass::COLUMN_REF ||
              key->Cast<duckdb::ColumnRefExpression>().IsQualified())
            continue;
          const auto *selected= selected_as(select, key->GetName());
          if (!selected || has_window(*selected))
            continue;
          keys.emplace_back(&key, selected->Copy());
          keys.back().second->ClearAlias();
        }
      ParsedExpressionIterator::EnumerateChildren(*expression, find);
    };
    for (auto &expression : select.select_list)
      find(expression);
    ParsedExpressionIterator::EnumerateQueryNodeModifiers(select, find);
    for (auto &key : keys)
      *key.first= std::move(key.second);
  }

  static void collect_results(QueryNode &node,
                              std::vector<SelectNode *> &results)
  {
    if (node.type == QueryNodeType::SELECT_NODE)
      results.push_back(&node.Cast<SelectNode>());
    if (node.type == QueryNodeType::SET_OPERATION_NODE)
      for (auto &child : node.Cast<duckdb::SetOperationNode>().children)
        collect_results(*child, results);
  }

  void expand_star(
      SelectNode &select,
      const std::vector<std::pair<std::string, std::string>> &names)
  {
    auto &list= select.select_list;
    const size_t others= list.size() - 1, columns= names.size();
    if (std::count_if(list.begin(), list.end(), is_star) != 1 ||
        columns <= others)
      return;
    const size_t place=
        std::find_if(list.begin(), list.end(), is_star) - list.begin();
    duckdb::vector<ParsedPtr> expanded;
    for (size_t i= place; i < place + columns - others; i++)
    {
      const auto &column= names[i];
      if (column.second.empty())
        return;
      expanded.push_back(duckdb::make_uniq<duckdb::ColumnRefExpression>(
          Identifier(column.second), Identifier(column.first)));
    }
    list.erase(list.begin() + place);
    list.insert(list.begin() + place,
                std::make_move_iterator(expanded.begin()),
                std::make_move_iterator(expanded.end()));
    m_stars--;
  }

  void check(QueryNode &node, bool has_order)
  {
    for (auto &cte : node.cte_map.map)
      if (cte.second->query_node)
        check(*cte.second->query_node,
              !cte.second->aliases.empty() || m_stars > 1);
    if (node.type == QueryNodeType::SET_OPERATION_NODE)
      for (auto &child : node.Cast<duckdb::SetOperationNode>().children)
        check(*child, true);
    if (node.type == QueryNodeType::RECURSIVE_CTE_NODE)
    {
      auto &recursive= node.Cast<duckdb::RecursiveCTENode>();
      check(*recursive.left, true);
      check(*recursive.right, true);
    }
    if (node.type != QueryNodeType::SELECT_NODE)
      return;
    auto &select= node.Cast<SelectNode>();
    const bool shows_star= has_star(select);
    if (has_order && select.from_table &&
        std::any_of(select.select_list.begin(), select.select_list.end(),
                    [](const ParsedPtr &expression) {
                      return is_star(expression) &&
                             expression->Cast<duckdb::StarExpression>()
                                 .RelationName()
                                 .empty();
                    }) &&
        merges_columns(*select.from_table))
      m_refusal= "* of a join with USING, whose columns DuckDB sorts "
                 "in another way";
    auto check_subquery= [&](duckdb::SubqueryExpression &subquery) {
      check(*subquery.SubqueryMutable()->node,
            subquery.GetSubqueryType() != duckdb::SubqueryType::EXISTS &&
                subquery.GetSubqueryType() !=
                    duckdb::SubqueryType::NOT_EXISTS);
    };
    auto check_expression= [&](ParsedPtr &expression) {
      visit_subqueries(*expression, check_subquery);
    };
    visit_expressions(select, check_expression);
    if (select.from_table)
      visit_tables(*select.from_table, check_expression,
                   [&](duckdb::SubqueryRef &derived) {
                     check(*derived.subquery->node,
                           shows_star || !derived.column_name_alias.empty());
                   });
  }

  const ResultShape &m_shape;
  std::vector<SelectNode *> m_selects;
  size_t m_stars= 0;
  bool m_windows= false;
  bool m_merged_joins= false;
  std::string m_refusal;
};

bool hides_column(const SelectNode &select, const ParsedExpression &group)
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

void sort_rollup(SelectNode &select)
{
  using duckdb::OrderByNullType;
  using duckdb::OrderType;
  if (select.groups.grouping_sets.size() < 2)
    return;
  for (const auto &modifier : select.modifiers)
    if (modifier->type != duckdb::ResultModifierType::LIMIT_MODIFIER)
      return;
  auto order= duckdb::make_uniq<duckdb::OrderModifier>();
  for (const auto &group : select.groups.group_expressions)
  {
    auto key= group->Copy();
    if (key->GetExpressionClass() == ExpressionClass::CONSTANT)
    {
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
      limit(*cte);
  }

private:
  static constexpr uint64_t DEFAULT_STEPS= 1000;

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

  static bool only_tables(const duckdb::TableRef &table)
  {
    if (table.type != duckdb::TableReferenceType::JOIN)
      return table.type == duckdb::TableReferenceType::BASE_TABLE;
    const auto &join= table.Cast<duckdb::JoinRef>();
    return only_tables(*join.left) && only_tables(*join.right);
  }

  static bool only_copies(QueryNode &node, const Identifier &name)
  {
    if (node.type != QueryNodeType::SELECT_NODE)
      return false;
    const auto &select= node.Cast<SelectNode>();
    return select.from_table && only_tables(*select.from_table) &&
           count_names(*select.from_table, name) == 1 &&
           std::all_of(select.select_list.begin(), select.select_list.end(),
                       [](const ParsedPtr &expression) {
                         return expression->GetExpressionClass() ==
                                ExpressionClass::COLUMN_REF;
                       });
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
    return node.modifiers.empty();
  }

  static bool sums_up(const SelectNode &select)
  {
    return !select.groups.group_expressions.empty() || select.having ||
           !select.modifiers.empty();
  }

  void limit(duckdb::CommonTableExpressionInfo &cte)
  {
    auto &node= cte.query_node->Cast<duckdb::RecursiveCTENode>();
    const Identifier name= node.ctename;
    const size_t uses= count_names(*node.right, name);
    if (!uses && !count_names(*node.left, name))
      return;
    if (!node.union_all && m_steps >= DEFAULT_STEPS && uses == 1 &&
        !count_names(*node.left, name) && only_copies(*node.right, name))
      return;
    m_refusal= "a recursive CTE whose steps DuckDB cannot count";
    if (uses != 1 || count_names(*node.left, name) || !node.union_all ||
        !m_steps || node.right->type != QueryNodeType::SELECT_NODE)
      return;
    auto &select= node.right->Cast<SelectNode>();
    auto *table=
        select.from_table ? find_kept(*select.from_table, name) : nullptr;
    if (!table || sums_up(select) || !start_steps(*node.left))
      return;

    const Identifier alias= table->alias.empty() ? name : table->alias;
    auto step= [&]() {
      return duckdb::make_uniq<duckdb::ColumnRefExpression>(
          Identifier(STEP_COLUMN), alias);
    };
    duckdb::vector<ParsedPtr> arguments;
    arguments.push_back(step());
    arguments.push_back(number((int64_t) m_steps));
    select.select_list.push_back(duckdb::make_uniq<duckdb::FunctionExpression>(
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
    m_refusal.clear();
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

}

bool compare_dates_with_datetimes(duckdb::SQLStatement &statement,
                                  const std::set<std::string> &texts)
{
  DatetimeRewrite rewrite(texts);
  auto visit= [&](QueryNode &node) {
    if (node.type != QueryNodeType::SELECT_NODE)
      return;
    auto expression= [&](ParsedPtr &root) { rewrite.expression(*root); };
    auto &select= node.Cast<SelectNode>();
    visit_expressions(select, expression);
    if (select.from_table)
      visit_tables(*select.from_table, expression,
                   [](duckdb::SubqueryRef &) {});
  };
  visit_nodes(*statement.Cast<duckdb::SelectStatement>().node, visit);
  return rewrite.complete();
}

std::string shape_mariadb_result(duckdb::SelectStatement &statement,
                                 const ResultShape &shape)
{
  NameResolver names(shape);
  names.resolve(*statement.node);
  if (!names.refusal().empty())
    return names.refusal();
  auto sort= [&](QueryNode &node) {
    if (node.type == QueryNodeType::SELECT_NODE &&
        (&node == statement.node.get() || !node.modifiers.empty()))
      sort_rollup(node.Cast<SelectNode>());
  };
  visit_nodes(*statement.node, sort);
  RecursionLimit recursion(shape.recursion_steps);
  recursion.add(*statement.node);
  return recursion.refusal();
}

duckdb::unique_ptr<duckdb::SQLStatement>
count_rows_statement(const duckdb::SQLStatement &statement)
{
  auto copy= statement.Copy();
  auto rows= duckdb::unique_ptr_cast<duckdb::SQLStatement,
                                     duckdb::SelectStatement>(std::move(copy));
  auto &modifiers= rows->node->modifiers;
  for (auto it= modifiers.begin(); it != modifiers.end();)
    if ((*it)->type == duckdb::ResultModifierType::LIMIT_MODIFIER ||
        (*it)->type == duckdb::ResultModifierType::ORDER_MODIFIER)
      it= modifiers.erase(it);
    else
      ++it;

  auto count= duckdb::make_uniq<SelectNode>();
  count->select_list.push_back(duckdb::make_uniq<duckdb::FunctionExpression>(
      Identifier("count_star"), duckdb::vector<ParsedPtr>()));
  count->from_table= duckdb::make_uniq<duckdb::SubqueryRef>(std::move(rows));
  auto result= duckdb::make_uniq<duckdb::SelectStatement>();
  result->node= std::move(count);
  return std::move(result);
}

void register_result_shape_functions(duckdb::DatabaseInstance &db)
{
  auto &catalog= duckdb::Catalog::GetSystemCatalog(db);
  auto transaction= duckdb::CatalogTransaction::GetSystemTransaction(db);
  duckdb::ScalarFunctionSet steps{Identifier(NEXT_STEP)};
  steps.AddFunction(duckdb::ScalarFunction(
      {duckdb::LogicalType::BIGINT, duckdb::LogicalType::BIGINT},
      duckdb::LogicalType::BIGINT, next_step));
  duckdb::CreateScalarFunctionInfo info(std::move(steps));
  info.on_conflict= duckdb::OnCreateConflict::REPLACE_ON_CONFLICT;
  catalog.CreateFunction(transaction, info);
}

bool take_recursion_limit_reached(duckdb::ClientContext &context)
{
  auto state= context.registered_state->Get<RecursionState>(RECURSION_STATE);
  return state && state->limit_reached.exchange(false);
}

}
