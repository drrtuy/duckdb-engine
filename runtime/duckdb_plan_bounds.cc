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
#include "duckdb_mariadb_round.h"
#include "duckdb_plan_columns.h"

#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_case_expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_window_expression.hpp"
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

static constexpr int SHORT_WIDTH= 18;

struct Bound
{
  /* The largest number without its sign */
  double most= std::numeric_limits<double>::infinity();
  /* The digits of the type if products of up to 18 digits have 18 */
  int width= 38;
};

} // namespace

/* How large the numbers of an expression can be, by the statistics of tables */
class PlanBounds : public PlanColumns<Bound>
{
public:
  PlanBounds(duckdb::ClientContext &context, duckdb::LogicalOperator &plan)
      : PlanColumns(plan), m_context(context)
  {
  }

  Bound of(const duckdb::Expression &expression,
           const duckdb::LogicalOperator &op) const
  {
    return find(expression, op);
  }

private:
  /* No table has more rows: a sum is not larger than that many numbers */
  static constexpr double MOST_ROWS= 1e10;

  static Bound of_type(const duckdb::LogicalType &type)
  {
    uint8_t width, scale;
    if (!type.GetDecimalProperties(width, scale))
      return {};
    return {std::pow(10.0, width - scale), width};
  }

  Bound find(const duckdb::Expression &expression,
             const duckdb::LogicalOperator &op) const override
  {
    using duckdb::ExpressionClass;
    const Bound type= of_type(expression.GetReturnType());
    Bound found= type;
    double largest= 0, sum= 0, product= 1;
    int width= 0, all_widths= 0;
    bool shrinks= false;
    auto add= [&](const duckdb::Expression &child) {
      const Bound bound= find(child, op);
      largest= std::max(largest, bound.most);
      sum+= bound.most;
      product*= bound.most;
      width= std::max(width, bound.width);
      all_widths+= bound.width;
      shrinks|= bound.width < of_type(child.GetReturnType()).width;
    };
    /* It is not known how the width of the others follows */
    auto finish= [&](double most) {
      found.most= most;
      if (shrinks)
        found.width= std::min(type.width, SHORT_WIDTH);
    };
    auto first_of= [&](const duckdb::vector<
                       duckdb::unique_ptr<duckdb::Expression>> &children) {
      return children.empty() ? type : find(*children[0], op);
    };
    switch (expression.GetExpressionClass())
    {
    case ExpressionClass::BOUND_COLUMN_REF:
      found= of_column(expression.Cast<duckdb::BoundColumnRefExpression>(), op);
      break;
    case ExpressionClass::BOUND_CONSTANT: {
      const auto &value=
          expression.Cast<duckdb::BoundConstantExpression>().GetValue();
      found.most= value.IsNull() ? 0 : magnitude(value);
      break;
    }
    case ExpressionClass::BOUND_CASE: {
      const auto &choice= expression.Cast<duckdb::BoundCaseExpression>();
      for (const auto &check : choice.CaseChecks())
        add(*check.then_expr);
      add(choice.Else());
      finish(largest);
      break;
    }
    case ExpressionClass::BOUND_AGGREGATE: {
      const auto &aggregate= expression.Cast<duckdb::BoundAggregateExpression>();
      const auto &name= aggregate.Function().GetName();
      for (const char *passing : {"min", "max", "first"})
        if (name == duckdb::Identifier(passing))
          found= first_of(aggregate.GetChildren());
      if (name == duckdb::Identifier("sum"))
        found.most= first_of(aggregate.GetChildren()).most * MOST_ROWS;
      break;
    }
    case ExpressionClass::BOUND_WINDOW: {
      const auto &window= expression.Cast<duckdb::BoundWindowExpression>();
      const auto &aggregate= window.AggregateFunction();
      if (!aggregate)
      {
        found= first_of(window.GetChildren());
        found.width= std::min(found.width, SHORT_WIDTH);
      }
      else if (aggregate->GetName() == duckdb::Identifier("sum"))
        found.most= first_of(window.GetChildren()).most * MOST_ROWS;
      else if (aggregate->GetName() == duckdb::Identifier("min") ||
               aggregate->GetName() == duckdb::Identifier("max"))
        found= first_of(window.GetChildren());
      break;
    }
    case ExpressionClass::BOUND_FUNCTION: {
      const auto &function= expression.Cast<duckdb::BoundFunctionExpression>();
      const auto &children= function.GetChildren();
      if (duckdb::BoundCastExpression::IsCast(expression))
      {
        if (children[0]->GetReturnType().IsNumeric())
          found= find(*children[0], op);
        break;
      }
      for (const auto &child : children)
        add(*child);
      const auto &name= function.Function().GetName();
      auto is_any= [&](std::initializer_list<const char *> names) {
        return std::any_of(names.begin(), names.end(), [&](const char *other) {
          return name == duckdb::Identifier(other);
        });
      };
      uint8_t own= 0, scale= 0;
      expression.GetReturnType().GetDecimalProperties(own, scale);
      if (is_any({"*"}))
      {
        found.most= product;
        if (width <= SHORT_WIDTH && scale < SHORT_WIDTH)
          found.width= std::min(all_widths, SHORT_WIDTH);
      }
      else if (is_any({"+", "-"}))
      {
        found.most= sum;
        found.width= children.size() == 1 ? width : width + 1;
      }
      else if (is_any({MARIADB_QUOTIENT, MARIADB_FULL_QUOTIENT,
                       MARIADB_EXACT_QUOTIENT}))
        finish(find(*children[0], op).most * most_of_reciprocal(*children[1]));
      else if (is_any({"round", "floor", "ceil", "ceiling", "abs",
                       MARIADB_WITH_SCALE, MARIADB_SHOWN}))
        finish(find(*children[0], op).most + 1);
      else
        finish(is_any({"greatest", "least"}) ? largest : type.most);
      break;
    }
    case ExpressionClass::BOUND_OPERATOR:
      duckdb::ExpressionIterator::EnumerateChildren(expression, add);
      finish(expression.GetExpressionType() ==
                     duckdb::ExpressionType::OPERATOR_COALESCE
                 ? largest
                 : type.most);
      break;
    default:
      finish(type.most);
      break;
    }
    /* 0 * infinity */
    if (std::isnan(found.most))
      found.most= type.most;
    return {std::min(found.most, type.most), std::min(found.width, type.width)};
  }

  /* 1/b, for the smallest b that is not 0 */
  static double most_of_reciprocal(const duckdb::Expression &divisor)
  {
    const auto &number=
        duckdb::BoundCastExpression::IsCast(divisor)
            ? duckdb::BoundCastExpression::Child(
                  divisor.Cast<duckdb::BoundFunctionExpression>())
            : divisor;
    if (number.GetExpressionClass() == duckdb::ExpressionClass::BOUND_CONSTANT)
      return 1 / magnitude(number.Cast<duckdb::BoundConstantExpression>()
                               .GetValue());
    uint8_t width, scale;
    return number.GetReturnType().GetDecimalProperties(width, scale)
               ? std::pow(10.0, scale)
               : std::numeric_limits<double>::infinity();
  }

  Bound of_table(const duckdb::LogicalGet &get, size_t column) const override
  {
    if (column >= get.returned_types.size())
      return {};
    const Bound type= of_type(get.returned_types[column]);
    if (!get.function.statistics_extended || !std::isfinite(type.most))
      return type;
    duckdb::TableFunctionGetStatisticsInput input(get.bind_data.get(),
                                                  duckdb::ColumnIndex(column));
    const auto statistics= get.function.statistics_extended(m_context, input);
    if (!statistics || !duckdb::NumericStats::HasMinMax(*statistics))
      return type;
    const double most=
        std::max(magnitude(duckdb::NumericStats::Min(*statistics)),
                 magnitude(duckdb::NumericStats::Max(*statistics)));
    return {std::min(type.most, most), type.width};
  }

  Bound merge(Bound a, Bound b) const override
  {
    return {std::max(a.most, b.most), std::min(a.width, b.width)};
  }

  static double magnitude(const duckdb::Value &value)
  {
    duckdb::Value number= value;
    return !number.IsNull() &&
                   number.DefaultTryCastAs(duckdb::LogicalType::DOUBLE)
               ? std::fabs(number.GetValue<double>())
               : std::numeric_limits<double>::infinity();
  }

  duckdb::ClientContext &m_context;
};

namespace
{

class DecimalVisitor : public duckdb::LogicalOperatorVisitor
{
public:
  DecimalVisitor(duckdb::ClientContext &context, duckdb::LogicalOperator &plan)
      : m_bounds(context, plan)
  {
  }

  void VisitOperator(duckdb::LogicalOperator &op) override
  {
    /* Its numbers can grow with each round */
    if (op.type == duckdb::LogicalOperatorType::LOGICAL_RECURSIVE_CTE)
      m_is_recursive= true;
    VisitOperatorChildren(op);
    m_op= &op;
    VisitOperatorExpressions(op);
  }

  void VisitExpression(duckdb::unique_ptr<duckdb::Expression> *expression)
      override
  {
    visit(**expression);
  }

  DecimalPlan result() const
  {
    return m_is_recursive ? DecimalPlan{false, true} : m_result;
  }

private:
  void visit(const duckdb::Expression &expression)
  {
    uint8_t width, scale;
    if (expression.GetExpressionClass() ==
            duckdb::ExpressionClass::BOUND_FUNCTION &&
        expression.GetReturnType().id() == duckdb::LogicalTypeId::DECIMAL &&
        expression.GetReturnType().GetDecimalProperties(width, scale) &&
        width > SHORT_WIDTH)
    {
      const auto &name= expression.Cast<duckdb::BoundFunctionExpression>()
                            .Function()
                            .GetName();
      const bool is_product= name == duckdb::Identifier("*");
      if (is_product || name == duckdb::Identifier("+") ||
          name == duckdb::Identifier("-"))
      {
        const Bound bound= m_bounds.of(expression, *m_op);
        const double digits= bound.most * std::pow(10.0, scale);
        if (is_product && bound.width <= SHORT_WIDTH && !(digits < 0.99e18))
          m_result.short_products= false;
        if (width == 38 && !(digits < 0.99e38))
          m_result.double_quotients= true;
      }
    }
    duckdb::ExpressionIterator::EnumerateChildren(
        expression, [&](const duckdb::Expression &child) { visit(child); });
  }

  PlanBounds m_bounds;
  const duckdb::LogicalOperator *m_op= nullptr;
  DecimalPlan m_result{true, false};
  bool m_is_recursive= false;
};

} // namespace

DecimalPlan plan_decimals(duckdb::ClientContext &context,
                          duckdb::LogicalOperator &plan)
{
  DecimalVisitor visitor(context, plan);
  visitor.VisitOperator(plan);
  return visitor.result();
}

LargestNumbers::LargestNumbers(duckdb::ClientContext &context,
                               duckdb::LogicalOperator &plan)
    : m_bounds(std::make_unique<PlanBounds>(context, plan))
{
}

LargestNumbers::~LargestNumbers()= default;

double LargestNumbers::of(const duckdb::Expression &expression,
                          const duckdb::LogicalOperator &op) const
{
  return m_bounds->of(expression, op).most;
}

static thread_local DecimalPlan bound_with;

UseDecimalPlan::UseDecimalPlan(DecimalPlan plan) { bound_with= plan; }
UseDecimalPlan::~UseDecimalPlan() { bound_with= {}; }
DecimalPlan UseDecimalPlan::current() { return bound_with; }

} // namespace myduck
