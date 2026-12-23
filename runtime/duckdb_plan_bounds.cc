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
#include "duckdb_plan_columns.h"

#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_case_expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/storage/statistics/base_statistics.hpp"
#include "duckdb/storage/statistics/numeric_stats.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace myduck
{

namespace
{

struct Bound
{
  double most= std::numeric_limits<double>::infinity();
};

/* How large the numbers of an expression can be, by the statistics of tables */
class PlanBounds : public PlanColumns<Bound>
{
public:
  PlanBounds(duckdb::ClientContext &context, duckdb::LogicalOperator &plan)
      : PlanColumns(plan), m_context(context)
  {
  }

  double most(const duckdb::Expression &expression,
              const duckdb::LogicalOperator &op) const
  {
    return find(expression, op).most;
  }

private:
  static double most_of_type(const duckdb::LogicalType &type)
  {
    uint8_t width, scale;
    return type.GetDecimalProperties(width, scale)
               ? std::pow(10.0, width - scale)
               : std::numeric_limits<double>::infinity();
  }

  Bound find(const duckdb::Expression &expression,
             const duckdb::LogicalOperator &op) const override
  {
    using duckdb::ExpressionClass;
    const double type_most= most_of_type(expression.GetReturnType());
    double most= type_most;
    double largest= 0, sum= 0, product= 1;
    auto add= [&](const duckdb::Expression &child) {
      const double value= find(child, op).most;
      largest= std::max(largest, value);
      sum+= value;
      product*= value;
    };
    switch (expression.GetExpressionClass())
    {
    case ExpressionClass::BOUND_COLUMN_REF:
      most= of_column(expression.Cast<duckdb::BoundColumnRefExpression>(), op)
                .most;
      break;
    case ExpressionClass::BOUND_CONSTANT: {
      const auto &value=
          expression.Cast<duckdb::BoundConstantExpression>().GetValue();
      most= value.IsNull() ? 0 : magnitude(value);
      break;
    }
    case ExpressionClass::BOUND_CASE: {
      const auto &choice= expression.Cast<duckdb::BoundCaseExpression>();
      for (const auto &check : choice.CaseChecks())
        add(*check.then_expr);
      add(choice.Else());
      most= largest;
      break;
    }
    case ExpressionClass::BOUND_AGGREGATE: {
      const auto &aggregate= expression.Cast<duckdb::BoundAggregateExpression>();
      for (const char *name : {"min", "max", "first"})
        if (aggregate.Function().GetName() == duckdb::Identifier(name) &&
            aggregate.GetChildren().size() == 1)
          most= find(*aggregate.GetChildren()[0], op).most;
      break;
    }
    case ExpressionClass::BOUND_FUNCTION: {
      const auto &function= expression.Cast<duckdb::BoundFunctionExpression>();
      const auto &name= function.Function().GetName();
      if (duckdb::BoundCastExpression::IsCast(expression))
      {
        if (function.GetChildren()[0]->GetReturnType().IsNumeric())
          most= find(*function.GetChildren()[0], op).most;
        break;
      }
      const bool multiplies= name == duckdb::Identifier("*");
      if (!multiplies && name != duckdb::Identifier("+") &&
          name != duckdb::Identifier("-"))
        break;
      for (const auto &child : function.GetChildren())
        add(*child);
      most= multiplies ? product : sum;
      break;
    }
    default:
      break;
    }
    return {std::min(std::isnan(most) ? type_most : most, type_most)};
  }

  Bound of_table(const duckdb::LogicalGet &get, size_t column) const override
  {
    if (column >= get.returned_types.size())
      return {};
    const double most= most_of_type(get.returned_types[column]);
    if (!get.function.statistics_extended || !std::isfinite(most))
      return {most};
    duckdb::TableFunctionGetStatisticsInput input(get.bind_data.get(),
                                                  duckdb::ColumnIndex(column));
    const auto statistics= get.function.statistics_extended(m_context, input);
    if (!statistics || !duckdb::NumericStats::HasMinMax(*statistics))
      return {most};
    return {std::min(
        most,
        std::max(magnitude(duckdb::NumericStats::Min(*statistics)),
                 magnitude(duckdb::NumericStats::Max(*statistics))))};
  }

  Bound merge(Bound a, Bound b) const override
  {
    return {std::max(a.most, b.most)};
  }

  static double magnitude(const duckdb::Value &value)
  {
    duckdb::Value number= value;
    return number.DefaultTryCastAs(duckdb::LogicalType::DOUBLE)
               ? std::fabs(number.GetValue<double>())
               : std::numeric_limits<double>::infinity();
  }

  duckdb::ClientContext &m_context;
};

static constexpr int SHORT_WIDTH= 18;

/* The width of a DECIMAL if products of up to 18 digits have 18 */
static int short_width(const duckdb::Expression &expression)
{
  uint8_t width, scale;
  if (!expression.GetReturnType().GetDecimalProperties(width, scale))
    return 38;
  if (width <= SHORT_WIDTH ||
      expression.GetExpressionClass() != duckdb::ExpressionClass::BOUND_FUNCTION)
    return width;
  const auto &function= expression.Cast<duckdb::BoundFunctionExpression>();
  const auto &children= function.GetChildren();
  const auto &name= function.Function().GetName();
  if (duckdb::BoundCastExpression::IsCast(expression))
    return std::min<int>(width, short_width(*children[0]));
  if (children.size() != 2)
    return width;
  const int a= short_width(*children[0]), b= short_width(*children[1]);
  if (name == duckdb::Identifier("*"))
    return a <= SHORT_WIDTH && b <= SHORT_WIDTH && scale < SHORT_WIDTH
               ? std::min(a + b, SHORT_WIDTH)
               : width;
  if (name == duckdb::Identifier("+") || name == duckdb::Identifier("-"))
    return std::min<int>(std::max(a, b) + 1, width);
  return width;
}

class ProductVisitor : public duckdb::LogicalOperatorVisitor
{
public:
  ProductVisitor(duckdb::ClientContext &context, duckdb::LogicalOperator &plan)
      : m_bounds(context, plan)
  {
  }

  void VisitOperator(duckdb::LogicalOperator &op) override
  {
    VisitOperatorChildren(op);
    m_op= &op;
    VisitOperatorExpressions(op);
  }

  void VisitExpression(duckdb::unique_ptr<duckdb::Expression> *expression)
      override
  {
    visit(**expression);
  }

  bool are_short() const { return m_short; }

private:
  void visit(const duckdb::Expression &expression)
  {
    uint8_t width, scale;
    if (expression.GetExpressionClass() ==
            duckdb::ExpressionClass::BOUND_FUNCTION &&
        expression.GetReturnType().id() == duckdb::LogicalTypeId::DECIMAL &&
        expression.GetReturnType().GetDecimalProperties(width, scale) &&
        width > SHORT_WIDTH && short_width(expression) <= SHORT_WIDTH &&
        expression.Cast<duckdb::BoundFunctionExpression>()
                .Function()
                .GetName() == duckdb::Identifier("*"))
      m_short= m_short && m_bounds.most(expression, *m_op) *
                                  std::pow(10.0, scale) <
                              0.99e18;
    duckdb::ExpressionIterator::EnumerateChildren(
        expression, [&](const duckdb::Expression &child) { visit(child); });
  }

  PlanBounds m_bounds;
  const duckdb::LogicalOperator *m_op= nullptr;
  bool m_short= true;
};

} // namespace

bool products_are_short(duckdb::ClientContext &context,
                        duckdb::LogicalOperator &plan)
{
  ProductVisitor visitor(context, plan);
  visitor.VisitOperator(plan);
  return visitor.are_short();
}

static thread_local bool keeps_short= false;

ShortProducts::ShortProducts(bool are_short) { keeps_short= are_short; }
ShortProducts::~ShortProducts() { keeps_short= false; }
bool ShortProducts::are_kept() { return keeps_short; }

} // namespace myduck
