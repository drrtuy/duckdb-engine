#include <my_global.h>

#undef UNKNOWN

#include "duckdb.hpp"
#include "duckdb_null_order.h"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/optimizer/optimizer_extension.hpp"
#include "duckdb/parser/constraints/not_null_constraint.hpp"
#include "duckdb/parser/constraints/unique_constraint.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_window_expression.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_window.hpp"

namespace myduck
{

static bool is_not_null_column(const duckdb::LogicalGet &get,
                               duckdb::ProjectionIndex position)
{
  auto table= get.GetTable();
  const auto &ids= get.GetColumnIds();
  if (!table || position.GetIndex() >= ids.size())
    return false;
  const auto &id= ids[position.GetIndex()];
  if (id.IsVirtualColumn() || id.HasChildren())
    return false;
  const duckdb::LogicalIndex column(id.GetPrimaryIndex());
  for (const auto &constraint : table->GetConstraints())
  {
    if (constraint->type == duckdb::ConstraintType::NOT_NULL &&
        constraint->Cast<duckdb::NotNullConstraint>().index == column)
      return true;
  }
  return false;
}

static bool never_null(const duckdb::Expression &expression,
                       const duckdb::LogicalOperator &source)
{
  if (expression.GetExpressionClass() !=
      duckdb::ExpressionClass::BOUND_COLUMN_REF)
    return false;
  const auto &binding=
      expression.Cast<duckdb::BoundColumnRefExpression>().Binding();
  switch (source.type)
  {
  case duckdb::LogicalOperatorType::LOGICAL_FILTER:
    return never_null(expression, *source.children[0]);
  case duckdb::LogicalOperatorType::LOGICAL_PROJECTION: {
    const auto &projection= source.Cast<duckdb::LogicalProjection>();
    return binding.table_index == projection.table_index &&
           binding.column_index.GetIndex() < projection.expressions.size() &&
           never_null(*projection.expressions[binding.column_index.GetIndex()],
                      *source.children[0]);
  }
  case duckdb::LogicalOperatorType::LOGICAL_GET: {
    const auto &get= source.Cast<duckdb::LogicalGet>();
    return binding.table_index == get.table_index &&
           is_not_null_column(get, binding.column_index);
  }
  default:
    return false;
  }
}

static void prefer_nulls_last(duckdb::vector<duckdb::BoundOrderByNode> &orders,
                              const duckdb::LogicalOperator &source)
{
  for (auto &order : orders)
    if (order.null_order == duckdb::OrderByNullType::NULLS_FIRST &&
        never_null(*order.expression, source))
      order.null_order= duckdb::OrderByNullType::NULLS_LAST;
}

static void visit(duckdb::LogicalOperator &plan)
{
  for (auto &child : plan.children)
    visit(*child);
  if (plan.type == duckdb::LogicalOperatorType::LOGICAL_ORDER_BY)
    prefer_nulls_last(plan.Cast<duckdb::LogicalOrder>().orders,
                      *plan.children[0]);
  else if (plan.type == duckdb::LogicalOperatorType::LOGICAL_WINDOW)
    for (auto &expression : plan.expressions)
      prefer_nulls_last(expression->Cast<duckdb::BoundWindowExpression>()
                            .OrderByMutable(),
                        *plan.children[0]);
}

static void drop_unneeded_null_order(
    duckdb::OptimizerExtensionInput &,
    duckdb::unique_ptr<duckdb::LogicalOperator> &plan)
{
  visit(*plan);
}

void register_null_order_optimizer(duckdb::DatabaseInstance &db)
{
  duckdb::OptimizerExtension extension;
  extension.pre_optimize_function= drop_unneeded_null_order;
  duckdb::OptimizerExtension::Register(duckdb::DBConfig::GetConfig(db),
                                       std::move(extension));
}

} // namespace myduck
