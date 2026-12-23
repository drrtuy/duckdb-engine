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

#pragma once

#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/query_node/recursive_cte_node.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/query_node/set_operation_node.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/joinref.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"

namespace myduck
{

using duckdb::ExpressionClass;
using duckdb::Identifier;
using duckdb::ParsedExpression;
using duckdb::ParsedExpressionIterator;
using duckdb::QueryNode;
using duckdb::QueryNodeType;
using duckdb::SelectNode;
using ParsedPtr= duckdb::unique_ptr<ParsedExpression>;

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

} // namespace myduck
