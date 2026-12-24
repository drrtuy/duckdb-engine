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

#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/operator/logical_cte.hpp"
#include "duckdb/planner/operator/logical_cteref.hpp"
#include "duckdb/planner/operator/logical_delim_get.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_set_operation.hpp"
#include "duckdb/planner/operator/logical_window.hpp"

#include <vector>

namespace myduck
{

/**
  Follows the columns of a bound plan down to the expressions and tables that
  they come from, to find what DuckDB's types do not tell about them.
*/
template <class T>
class PlanColumns
{
protected:
  using LogicalOperator= duckdb::LogicalOperator;
  using LogicalOperatorType= duckdb::LogicalOperatorType;

  explicit PlanColumns(LogicalOperator &plan) { find_operators(plan); }
  virtual ~PlanColumns()= default;

  /* Of an expression in this operator, for a column from find_column() */
  virtual T find(const duckdb::Expression &expression,
                 const LogicalOperator &op) const= 0;
  virtual T of_table(const duckdb::LogicalGet &get, size_t column) const= 0;
  virtual T merge(T a, T b) const= 0;

  /* In the children of the operator */
  T of_column(const duckdb::BoundColumnRefExpression &column,
              const LogicalOperator &op) const
  {
    T value= T();
    for (const auto &child : op.children)
      if (find_column(column.Binding(), *child, value))
        break;
    return value;
  }

private:
  void find_operators(LogicalOperator &op);
  static bool contains(const LogicalOperator &op,
                       const LogicalOperator &wanted);
  bool find_column(const duckdb::ColumnBinding &binding,
                   const LogicalOperator &source, T &value) const;
  bool find_result(size_t position, const LogicalOperator &source,
                   T &value) const;

  std::vector<const duckdb::LogicalCTE *> m_ctes;
  std::vector<const duckdb::LogicalComparisonJoin *> m_delim_joins;
};

template <class T>
void PlanColumns<T>::find_operators(LogicalOperator &op)
{
  if (op.type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE ||
      op.type == LogicalOperatorType::LOGICAL_RECURSIVE_CTE)
    m_ctes.push_back(&op.Cast<duckdb::LogicalCTE>());
  if (op.type == LogicalOperatorType::LOGICAL_DELIM_JOIN)
    m_delim_joins.push_back(&op.Cast<duckdb::LogicalComparisonJoin>());
  for (auto &child : op.children)
    find_operators(*child);
}

template <class T>
bool PlanColumns<T>::contains(const LogicalOperator &op,
                              const LogicalOperator &wanted)
{
  if (&op == &wanted)
    return true;
  for (const auto &child : op.children)
    if (contains(*child, wanted))
      return true;
  return false;
}

template <class T>
bool PlanColumns<T>::find_result(size_t position, const LogicalOperator &source,
                                 T &value) const
{
  const auto bindings=
      const_cast<LogicalOperator &>(source).GetColumnBindings();
  return position < bindings.size() &&
         find_column(bindings[position], source, value);
}

/* False if the column is not from this operator or one below it */
template <class T>
bool PlanColumns<T>::find_column(const duckdb::ColumnBinding &binding,
                                 const LogicalOperator &source,
                                 T &value) const
{
  const size_t position= binding.column_index.GetIndex();
  auto take= [&](const duckdb::vector<duckdb::unique_ptr<duckdb::Expression>>
                      &expressions) {
    value= position < expressions.size()
                   ? find(*expressions[position], source)
                   : T();
    return true;
  };
  switch (source.type)
  {
  case LogicalOperatorType::LOGICAL_PROJECTION:
    if (binding.table_index ==
        source.Cast<duckdb::LogicalProjection>().table_index)
      return take(source.expressions);
    return false;
  case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY: {
    const auto &aggregate= source.Cast<duckdb::LogicalAggregate>();
    if (binding.table_index == aggregate.group_index)
      return take(aggregate.groups);
    return binding.table_index == aggregate.aggregate_index &&
           take(aggregate.expressions);
  }
  case LogicalOperatorType::LOGICAL_WINDOW:
    if (binding.table_index ==
        source.Cast<duckdb::LogicalWindow>().window_index)
      return take(source.expressions);
    break;
  case LogicalOperatorType::LOGICAL_UNION:
  case LogicalOperatorType::LOGICAL_EXCEPT:
  case LogicalOperatorType::LOGICAL_INTERSECT: {
    if (binding.table_index !=
        source.Cast<duckdb::LogicalSetOperation>().table_index)
      return false;
    T all= T();
    for (const auto &child : source.children)
    {
      T one= T();
      find_result(position, *child, one);
      all= merge(all, one);
    }
    value= all;
    return true;
  }
  case LogicalOperatorType::LOGICAL_CTE_REF: {
    const auto &reference= source.Cast<duckdb::LogicalCTERef>();
    if (binding.table_index != reference.table_index)
      return false;
    for (const auto *cte : m_ctes)
      if (cte->table_index == reference.cte_index)
        find_result(position, *cte->children[0], value);
    return true;
  }
  case LogicalOperatorType::LOGICAL_RECURSIVE_CTE:
    if (binding.table_index != source.Cast<duckdb::LogicalCTE>().table_index)
      return false;
    find_result(position, *source.children[0], value);
    return true;
  case LogicalOperatorType::LOGICAL_DELIM_GET: {
    if (binding.table_index !=
        source.Cast<duckdb::LogicalDelimGet>().table_index)
      return false;
    /* The columns of the outer query, from the innermost join around it */
    for (auto join= m_delim_joins.rbegin(); join != m_delim_joins.rend();
         ++join)
    {
      const auto &columns= (*join)->duplicate_eliminated_columns;
      if (position >= columns.size() || !contains(**join, source))
        continue;
      value= find(*columns[position], **join);
      break;
    }
    return true;
  }
  case LogicalOperatorType::LOGICAL_GET: {
    const auto &get= source.Cast<duckdb::LogicalGet>();
    if (binding.table_index != get.table_index)
      return false;
    const auto &ids= get.GetColumnIds();
    if (position >= ids.size() || ids[position].IsVirtualColumn())
      return true;
    value= of_table(get, ids[position].GetPrimaryIndex());
    return true;
  }
  default:
    break;
  }
  for (const auto &child : source.children)
    if (find_column(binding, *child, value))
      return true;
  return false;
}

} // namespace myduck
