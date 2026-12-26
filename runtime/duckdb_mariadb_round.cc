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

#include <my_global.h>
#include "m_string.h"

#include "duckdb_mariadb_round.h"
#include "duckdb_mariadb_collation.h"
#include "duckdb_mariadb_integer.h"
#include "duckdb_plan_bounds.h"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/aggregate_function_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/scalar_function_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/operator/cast_operators.hpp"
#include "duckdb/common/operator/numeric_cast.hpp"
#include "duckdb/common/vector_operations/binary_executor.hpp"
#include "duckdb/common/vector_operations/unary_executor.hpp"
#include "duckdb/function/cast/cast_function_set.hpp"
#include "duckdb/function/cast/vector_cast_helpers.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/parser/parsed_data/create_aggregate_function_info.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/planner/expression.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_case_expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_window_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <functional>

namespace myduck
{

using duckdb::LogicalType;

/* Numbers from here on are integers */
static constexpr double FIRST_INTEGER= 4503599627370496.0;

/*
  What a few operations on DOUBLE can add to or take from a number. More than
  this would take 1767225600123.999 for the next integer.
*/
static double possible_error(double value)
{
  return std::min(std::fabs(value) / FIRST_INTEGER, 0.01);
}

/*
  12345.67 - 12345.67/1.2 has the error of its operands, which is much more in
  relation to a small difference.
*/
static double error_of_difference(double value)
{
  return std::max(possible_error(value), 1e-7);
}

static double exact_floor(double value)
{
  if (!(std::fabs(value) < FIRST_INTEGER))
    return value;
  return std::floor(value + possible_error(value));
}

static double exact_ceil(double value) { return -exact_floor(-value); }

template <double (*ERROR)(double)>
static double round_half_up(double value)
{
  if (!(std::fabs(value) < FIRST_INTEGER))
    return value;
  return std::copysign(std::floor(std::fabs(value) + 0.5 + ERROR(value)),
                       value);
}

static double exact_round(double value)
{
  return round_half_up<possible_error>(value);
}

static double exact_round_difference(double value)
{
  return round_half_up<error_of_difference>(value);
}

/* ROUND() of a DOUBLE column in MariaDB: my_double_round() */
static double nearest(double value) { return std::rint(value); }

template <double (*ROUND)(double)>
static double round_to(double value, int32_t digits)
{
  if (digits == 0)
    return ROUND(value);
  const double power= std::pow(10.0, std::abs(digits));
  if (digits < 0)
    return std::isinf(power) ? 0 : ROUND(value / power) * power;
  const double scaled= value * power;
  if (!(std::fabs(scaled) < FIRST_INTEGER))
    return value;
  return ROUND(scaled) / power;
}

template <double (*FUNCTION)(double)>
static void unary_func(duckdb::DataChunk &args, duckdb::ExpressionState &,
                       duckdb::Vector &result)
{
  duckdb::UnaryExecutor::Execute<double, double>(args.data[0], result,
                                                 args.size(), FUNCTION);
}

template <double (*ROUND)(double)>
static void round_to_func(duckdb::DataChunk &args, duckdb::ExpressionState &,
                          duckdb::Vector &result)
{
  duckdb::BinaryExecutor::Execute<double, int32_t, double>(
      args.data[0], args.data[1], result, args.size(), round_to<ROUND>);
}

static void round_float_func(duckdb::DataChunk &args,
                             duckdb::ExpressionState &,
                             duckdb::Vector &result)
{
  duckdb::UnaryExecutor::Execute<float, double>(
      args.data[0], result, args.size(),
      [](float value) { return nearest(value); });
}

static void round_float_to_func(duckdb::DataChunk &args,
                                duckdb::ExpressionState &,
                                duckdb::Vector &result)
{
  duckdb::BinaryExecutor::Execute<float, int32_t, double>(
      args.data[0], args.data[1], result, args.size(), round_to<nearest>);
}

static bool has_difference(const duckdb::Expression &expression)
{
  bool found= expression.GetExpressionClass() ==
                  duckdb::ExpressionClass::BOUND_FUNCTION &&
              expression.GetReturnType().id() ==
                  duckdb::LogicalTypeId::DOUBLE &&
              (expression.Cast<duckdb::BoundFunctionExpression>()
                       .Function()
                       .GetName() == duckdb::Identifier("-") ||
               expression.Cast<duckdb::BoundFunctionExpression>()
                       .Function()
                       .GetName() == duckdb::Identifier("+"));
  duckdb::ExpressionIterator::EnumerateChildren(
      expression, [&](const duckdb::Expression &child) {
        found= found || has_difference(child);
      });
  return found;
}

using Function= void (*)(duckdb::DataChunk &, duckdb::ExpressionState &,
                         duckdb::Vector &);

template <Function OF_DIFFERENCE>
static duckdb::unique_ptr<duckdb::FunctionData>
bind_rounding(duckdb::BindScalarFunctionInput &input)
{
  if (has_difference(*input.GetArguments()[0]))
    input.GetBoundFunction().SetFunctionCallback(OF_DIFFERENCE);
  return nullptr;
}

/* The text of ROUND(value, digits), with all the digits */
static void rounded_text_func(duckdb::DataChunk &args,
                              duckdb::ExpressionState &,
                              duckdb::Vector &result)
{
  duckdb::BinaryExecutor::Execute<double, int32_t, duckdb::string_t>(
      args.data[0], args.data[1], result, args.size(),
      [&](double value, int32_t digits) {
        char text[FLOATING_POINT_BUFFER];
        const size_t length=
            my_fcvt(value, std::min(std::max(digits, 0), 38), text, nullptr);
        return duckdb::StringVector::AddString(result, text, length);
      });
}

static void add_function(duckdb::Catalog &catalog,
                         duckdb::CatalogTransaction transaction,
                         const char *name, duckdb::ScalarFunction function)
{
  duckdb::ScalarFunctionSet set{duckdb::Identifier(name)};
  set.AddFunction(std::move(function));
  duckdb::CreateScalarFunctionInfo info(std::move(set));
  info.on_conflict= duckdb::OnCreateConflict::ALTER_ON_CONFLICT;
  catalog.CreateFunction(transaction, info);
}

/* FLOOR(id): a DOUBLE does not have all digits of a BIGINT */
static void same_number_func(duckdb::DataChunk &args,
                             duckdb::ExpressionState &, duckdb::Vector &result)
{
  result.Reference(args.data[0]);
}

static double plain_floor(double value) { return std::floor(value); }
static double plain_ceil(double value) { return std::ceil(value); }

static void register_rounding_functions(duckdb::Catalog &catalog,
                                        duckdb::CatalogTransaction transaction)
{
  const auto DOUBLE= LogicalType::DOUBLE;
  const auto INTEGER= LogicalType::INTEGER;
  add_function(catalog, transaction, "round",
               duckdb::ScalarFunction({DOUBLE}, DOUBLE,
                                      unary_func<exact_round>,
                                      bind_rounding<
                                          unary_func<exact_round_difference>>));
  add_function(catalog, transaction, "round",
               duckdb::ScalarFunction({DOUBLE, INTEGER}, DOUBLE,
                                      round_to_func<exact_round>,
                                      bind_rounding<round_to_func<
                                          exact_round_difference>>));
  add_function(catalog, transaction, "round",
               duckdb::ScalarFunction({LogicalType::FLOAT}, DOUBLE,
                                      round_float_func));
  add_function(catalog, transaction, "round",
               duckdb::ScalarFunction({LogicalType::FLOAT, INTEGER}, DOUBLE,
                                      round_float_to_func));
  add_function(catalog, transaction, MARIADB_ROUNDED_TEXT,
               duckdb::ScalarFunction({DOUBLE, INTEGER}, LogicalType::VARCHAR,
                                      rounded_text_func));
  add_function(catalog, transaction, "floor",
               duckdb::ScalarFunction({DOUBLE}, DOUBLE,
                                      unary_func<exact_floor>));
  for (auto name : {"ceil", "ceiling"})
    add_function(catalog, transaction, name,
                 duckdb::ScalarFunction({DOUBLE}, DOUBLE,
                                        unary_func<exact_ceil>));
  for (auto name : {"floor", "ceil", "ceiling"})
    for (const auto &type :
         {LogicalType::BIGINT, LogicalType::UBIGINT, LogicalType::HUGEINT})
      add_function(catalog, transaction, name,
                   duckdb::ScalarFunction({type}, type, same_number_func));
  add_function(catalog, transaction, MARIADB_ROUND_REAL,
               duckdb::ScalarFunction({DOUBLE}, DOUBLE, unary_func<nearest>));
  add_function(catalog, transaction, MARIADB_ROUND_REAL,
               duckdb::ScalarFunction({DOUBLE, INTEGER}, DOUBLE,
                                      round_to_func<nearest>));
  add_function(catalog, transaction, MARIADB_FLOOR_REAL,
               duckdb::ScalarFunction({DOUBLE}, DOUBLE,
                                      unary_func<plain_floor>));
  add_function(catalog, transaction, MARIADB_CEIL_REAL,
               duckdb::ScalarFunction({DOUBLE}, DOUBLE,
                                      unary_func<plain_ceil>));
}

/* ----------------------------------------------------------------
   Quotients
   ---------------------------------------------------------------- */

/* What is known of a quotient of integers and DECIMALs */
struct QuotientDigits
{
  /* The digits after the point that MariaDB calculates */
  int cut= 0;
  /* The digits of the DECIMAL */
  int digits= 0;
  /* Of the dividend, to get them */
  int shift= 0;
  /* All digits of the DECIMAL */
  int width= 38;
  /* Otherwise it is cut: 0.0049999... must stay below 0.005 */
  bool rounds= true;
};

static void keep_quotient();

/* Whether a number has up to 15 digits */
static bool is_short(double value)
{
  static const auto powers= [] {
    std::array<double, 23> list;
    list[0]= 1;
    for (size_t i= 1; i < list.size(); i++)
      list[i]= list[i - 1] * 10;
    return list;
  }();
  double digits= std::fabs(value);
  if (!(digits < 1e15))
    return true;
  size_t shift= 0;
  while (shift + 1 < powers.size() && digits * powers[shift + 1] < 1e15)
    shift++;
  digits*= powers[shift];
  return std::fabs(digits - std::rint(digits)) <= 0.3;
}

static void divide_doubles(duckdb::DataChunk &args, duckdb::Vector &result,
                           double power)
{
  keep_quotient();
  duckdb::BinaryExecutor::Execute<double, double, double>(
      args.data[0], args.data[1], result, args.size(),
      [&](double a, double b) -> duckdb::optional<double> {
        if (b == 0)
          return duckdb::nullopt;
        const double value= a / b;
        const double scaled= std::fabs(value) * power;
        if (!power)
          return value;
        if (scaled < FIRST_INTEGER)
          return std::copysign(exact_floor(scaled) / power, value);
        /*
          1/60 is cut after 18 digits: a bit too small, and 4.5 times it is
          less than 0.075. The error of a DOUBLE must not hide that.
        */
        return is_short(value) ? value : value * (1 - 8 / FIRST_INTEGER);
      });
}

static void quotient_func(duckdb::DataChunk &args, duckdb::ExpressionState &,
                          duckdb::Vector &result)
{
  divide_doubles(args, result, 0);
}

/* DuckDB must not make a DOUBLE of 5 / 100 before the rewriter sees it */
static void keep_quotient()
{
  if (text_constants_are_kept())
    throw duckdb::InvalidInputException("a constant of the query");
}

using uint128= unsigned __int128;

static const uint128 *powers_of_ten()
{
  static const auto powers= [] {
    std::array<uint128, 39> list;
    list[0]= 1;
    for (size_t i= 1; i < list.size(); i++)
      list[i]= list[i - 1] * 10;
    return list;
  }();
  return powers.data();
}

/* The next digits of a / b, for the remainder that is left */
static uint128 next_digits(uint128 &remainder, uint128 divisor, int digits)
{
  const uint128 *powers= powers_of_ten();
  static const auto largest_divisors= [] {
    std::array<uint128, 19> list;
    for (size_t i= 0; i < list.size(); i++)
      list[i]= ~(uint128) 0 / powers_of_ten()[i];
    return list;
  }();
  uint128 found= 0;
  while (digits)
  {
    /* As many at once as fit */
    int step= std::min(digits, 18);
    while (step > 1 && divisor > largest_divisors[step])
      step--;
    if (divisor > largest_divisors[1])
    {
      /* 38 digits: subtract instead of a multiplication that overflows */
      uint128 digit= 0, sum= 0;
      for (int i= 0; i < 10; i++)
      {
        const uint128 left= divisor - sum;
        if (remainder >= left)
        {
          sum= remainder - left;
          digit++;
        }
        else
          sum+= remainder;
      }
      remainder= sum;
      found= found * 10 + digit;
    }
    else
    {
      remainder*= powers[step];
      const uint128 next= remainder / divisor;
      found= found * powers[step] + next;
      remainder-= next * divisor;
    }
    digits-= step;
  }
  return found;
}

static uint128 magnitude(duckdb::hugeint_t value)
{
  const auto number= ((__int128) value.upper << 64) | value.lower;
  return number < 0 ? -(uint128) number : (uint128) number;
}

static duckdb::hugeint_t divide(duckdb::hugeint_t a, duckdb::hugeint_t b,
                                const QuotientDigits &data)
{
  const uint128 *powers= powers_of_ten();
  const uint128 divisor= magnitude(b);
  uint128 remainder= magnitude(a);
  uint128 value= remainder / divisor;
  remainder-= value * divisor;
  if (value >= powers[data.width - data.shift])
    throw_out_of_range("DECIMAL value is out of range in '/'");
  value= value * powers[data.shift] +
         next_digits(remainder, divisor, data.shift);
  if (data.rounds && data.cut > data.digits &&
      next_digits(remainder, divisor, 1) >= 5)
    value++;
  duckdb::hugeint_t result((int64_t) (value >> 64), (uint64_t) value);
  return (a.upper < 0) != (b.upper < 0) ? -result : result;
}

static void divide_decimals(duckdb::DataChunk &args, duckdb::Vector &result,
                            const QuotientDigits &data)
{
  keep_quotient();
  using duckdb::hugeint_t;
  duckdb::BinaryExecutor::Execute<hugeint_t, hugeint_t, hugeint_t>(
      args.data[0], args.data[1], result, args.size(),
      [&](hugeint_t a, hugeint_t b) -> duckdb::optional<hugeint_t> {
        if (b == hugeint_t(0))
          return duckdb::nullopt;
        return divide(a, b, data);
      });
}

/* decimal_div() of MariaDB keeps groups of 9 digits */
static int digits_of_groups(int digits) { return (digits + 8) / 9 * 9; }

int digits_of_quotient(int scale, int divisor_scale, int increment)
{
  const int groups= digits_of_groups(scale) + digits_of_groups(divisor_scale);
  return digits_of_groups(
      groups + std::max(0, increment - (groups - scale - divisor_scale)));
}

/* False for a DOUBLE that is not itself a quotient of exact numbers */
static bool is_exact_number(const duckdb::Expression &expression,
                            uint8_t &width, uint8_t &scale)
{
  if (expression.GetReturnType().GetDecimalProperties(width, scale))
    return true;
  if (expression.GetExpressionClass() != duckdb::ExpressionClass::BOUND_FUNCTION)
    return false;
  const auto &function= expression.Cast<duckdb::BoundFunctionExpression>();
  if (function.Function().GetName() != duckdb::Identifier(MARIADB_QUOTIENT))
    return false;
  uint8_t scales[2];
  for (int i= 0; i < 2; i++)
  {
    const duckdb::Expression *operand= function.GetChildren()[i].get();
    if (duckdb::BoundCastExpression::IsCast(*operand))
      operand= &duckdb::BoundCastExpression::Child(
          operand->Cast<duckdb::BoundFunctionExpression>());
    if (!is_exact_number(*operand, width, scales[i]))
      return false;
  }
  duckdb::Value increment;
  const auto &last= function.GetChildren()[2];
  if (last->GetExpressionClass() != duckdb::ExpressionClass::BOUND_CONSTANT)
    return false;
  increment= last->Cast<duckdb::BoundConstantExpression>().GetValue();
  scale= (uint8_t) std::min(
      digits_of_quotient(scales[0], scales[1], increment.GetValue<int32_t>()),
      255);
  return true;
}

static const duckdb::Expression &without_cast(const duckdb::Expression &expression)
{
  return duckdb::BoundCastExpression::IsCast(expression)
             ? duckdb::BoundCastExpression::Child(
                   expression.Cast<duckdb::BoundFunctionExpression>())
             : expression;
}

static bool is_named(const duckdb::Expression &expression,
                     std::initializer_list<const char *> names)
{
  if (expression.GetExpressionClass() != duckdb::ExpressionClass::BOUND_FUNCTION)
    return false;
  const auto &name=
      expression.Cast<duckdb::BoundFunctionExpression>().Function().GetName();
  return std::any_of(names.begin(), names.end(), [&](const char *other) {
    return name == duckdb::Identifier(other);
  });
}

static bool is_quotient(const duckdb::Expression &expression)
{
  return is_named(expression, {MARIADB_QUOTIENT, MARIADB_FULL_QUOTIENT,
                               MARIADB_EXACT_QUOTIENT});
}

int shown_digits(const duckdb::Expression &number,
                 const std::function<int(const duckdb::Expression &)> &column)
{
  using duckdb::ExpressionClass;
  const duckdb::Expression &expression= without_cast(number);
  uint8_t width= 0, type_scale= 0;
  const int own= expression.GetReturnType().GetDecimalProperties(width,
                                                                 type_scale)
                     ? type_scale
                     : UNKNOWN_DIGITS;
  auto of= [&](const duckdb::Expression &child) {
    return shown_digits(child, column);
  };
  int most= -1;
  auto take= [&](const duckdb::Expression &child) {
    if (child.GetReturnType().id() != duckdb::LogicalTypeId::SQLNULL)
      most= std::max(most, of(child));
  };
  auto first_of= [&](const duckdb::vector<
                     duckdb::unique_ptr<duckdb::Expression>> &children) {
    return children.empty() ? own : std::min(own, of(*children[0]));
  };
  switch (expression.GetExpressionClass())
  {
  case ExpressionClass::BOUND_COLUMN_REF:
    return column ? std::min(own, column(expression)) : own;
  case ExpressionClass::BOUND_AGGREGATE: {
    const auto &aggregate= expression.Cast<duckdb::BoundAggregateExpression>();
    for (const char *name : {"sum", "min", "max", "first"})
      if (aggregate.Function().GetName() == duckdb::Identifier(name))
        return first_of(aggregate.GetChildren());
    return own;
  }
  case ExpressionClass::BOUND_WINDOW: {
    const auto &window= expression.Cast<duckdb::BoundWindowExpression>();
    const auto &aggregate= window.AggregateFunction();
    if (!aggregate)
      return first_of(window.GetChildren());
    for (const char *name : {"sum", "min", "max", "first"})
      if (aggregate->GetName() == duckdb::Identifier(name))
        return first_of(window.GetChildren());
    return own;
  }
  case ExpressionClass::BOUND_CASE: {
    const auto &choice= expression.Cast<duckdb::BoundCaseExpression>();
    for (const auto &check : choice.CaseChecks())
      take(*check.then_expr);
    take(choice.Else());
    break;
  }
  case ExpressionClass::BOUND_OPERATOR:
    if (expression.GetExpressionType() !=
        duckdb::ExpressionType::OPERATOR_COALESCE)
      return own;
    duckdb::ExpressionIterator::EnumerateChildren(expression, take);
    break;
  case ExpressionClass::BOUND_FUNCTION: {
    const auto &children=
        expression.Cast<duckdb::BoundFunctionExpression>().GetChildren();
    if (is_quotient(expression))
    {
      const int dividend= of(*children[0]);
      if (dividend == UNKNOWN_DIGITS || children[2]->GetExpressionClass() !=
                                            ExpressionClass::BOUND_CONSTANT)
        return own;
      return std::min(dividend +
                          children[2]
                              ->Cast<duckdb::BoundConstantExpression>()
                              .GetValue()
                              .GetValue<int32_t>(),
                      38);
    }
    if (is_named(expression, {"*"}))
    {
      const int a= of(*children[0]), b= of(*children[1]);
      return a == UNKNOWN_DIGITS || b == UNKNOWN_DIGITS ? own
                                                        : std::min(a + b, 38);
    }
    if (!is_named(expression, {"+", "-", "abs", "greatest", "least", "%"}))
      return own;
    for (const auto &child : children)
      take(*child);
    break;
  }
  default:
    return own;
  }
  return most < 0 || most == UNKNOWN_DIGITS ? own : most;
}

/*
  A part of a calculation keeps all the digits of a quotient, unless too few
  are left for those before the point. MariaDB has 65, the rest is a DOUBLE.
*/
enum class QuotientType
{
  PART,
  SHOWN
};

static constexpr int DIGITS_OF_PART= 18;

template <QuotientType TYPE>
static void resolve_quotient(duckdb::ResolveScalarFunctionTypesInput &input)
{
  auto &function= input.GetBoundFunction();
  uint8_t width[2], scale[2];
  bool is_exact= true;
  for (int i= 0; i < 2; i++)
  {
    const auto &argument= input.GetArgument(i);
    const bool exact= is_exact_number(argument, width[i], scale[i]);
    if (!exact && !argument.GetReturnType().IsNumeric())
      throw duckdb::BinderException("%s is not a number",
                                    argument.GetReturnType().ToString());
    is_exact&= exact;
    function.GetArguments()[i]= LogicalType::DOUBLE;
  }
  if (!is_exact)
    return;
  const int increment= input.GetNonNullConstant(2).GetValue<int32_t>();
  QuotientDigits data;
  data.cut= digits_of_quotient(scale[0], scale[1], increment);
  data.digits= std::min(
      std::min<int>(shown_digits(input.GetArgument(0)), scale[0]) + increment,
      38);
  if (TYPE == QuotientType::PART)
    data.digits= std::min(data.cut, std::max({DIGITS_OF_PART, data.digits,
                                              (int) scale[0]}));
  data.shift= data.digits + scale[1] - scale[0];
  /* A sum has 38 digits in DuckDB, but hardly in fact */
  const int integer_digits=
      width[0] < 38 ? width[0] - scale[0] : std::min(width[0] - scale[0], 28);
  data.rounds= TYPE != QuotientType::PART;
  if (data.shift < 0 || data.shift > 38 ||
      input.GetArgument(0).GetReturnType().id() ==
          duckdb::LogicalTypeId::DOUBLE ||
      input.GetArgument(1).GetReturnType().id() ==
          duckdb::LogicalTypeId::DOUBLE ||
      std::min(width[0] - scale[0], 20) + scale[1] + data.digits > 38)
  {
    const double power= std::pow(10.0, data.cut);
    function.SetFunctionCallback([power](duckdb::DataChunk &args,
                                         duckdb::ExpressionState &,
                                         duckdb::Vector &result) {
      divide_doubles(args, result, power);
    });
    return;
  }
  if (UseDecimalPlan::current().checking_query && data.cut > 0 &&
      data.cut == scale[0] + increment && width[1] - scale[1] > increment)
  {
    const auto &divisor= input.GetArgument(1);
    if (divisor.GetExpressionClass() != duckdb::ExpressionClass::BOUND_CONSTANT)
      throw duckdb::BinderException("the quotient can be negative zero");
    const auto &value= divisor.Cast<duckdb::BoundConstantExpression>().GetValue();
    if (!value.IsNull() &&
        std::fabs(value.GetValue<double>()) > std::pow(10.0, increment))
      throw duckdb::BinderException("the quotient can be negative zero");
  }
  const auto dividend= input.GetArgument(0).GetReturnType().id();
  if (TYPE == QuotientType::PART && width[0] <= 18 && data.digits <= 18 &&
      (dividend == duckdb::LogicalTypeId::DECIMAL ||
       dividend == duckdb::LogicalTypeId::INTEGER) &&
      input.GetArgument(1).GetReturnType().id() == duckdb::LogicalTypeId::INTEGER &&
      input.GetArgument(1).GetExpressionClass() ==
          duckdb::ExpressionClass::BOUND_CONSTANT)
  {
    const auto &value= input.GetArgument(1)
                           .Cast<duckdb::BoundConstantExpression>()
                           .GetValue();
    const int divisor= value.IsNull() ? 0 : value.GetValue<int32_t>();
    const int64_t power= (int64_t) powers_of_ten()[data.shift];
    int needed= width[0] + data.shift;
    for (int d= divisor; d >= 10; d/= 10)
      needed--;
    if (divisor > 0 && needed <= 18 && power % divisor == 0)
    {
      function.GetArguments()[0]= LogicalType::DECIMAL(18, scale[0]);
      function.GetArguments()[1]= LogicalType::INTEGER;
      function.SetReturnType(LogicalType::DECIMAL(
          std::max({10, needed, data.digits}), data.digits));
      function.SetFunctionCallback([factor= power / divisor](
          duckdb::DataChunk &args, duckdb::ExpressionState &,
          duckdb::Vector &result) {
        keep_quotient();
        duckdb::UnaryExecutor::Execute<int64_t, int64_t>(
            args.data[0], result, args.size(),
            [factor](int64_t a) { return a * factor; });
      });
      return;
    }
  }
  /* No wider than needed: DuckDB combines two of 38 digits by losing some */
  data.width=
      std::min(std::max(integer_digits + scale[1] + data.digits, 19), 38);
  for (int i= 0; i < 2; i++)
    function.GetArguments()[i]=
        scale[i] ? LogicalType::DECIMAL(38, scale[i]) : LogicalType::HUGEINT;
  function.SetReturnType(LogicalType::DECIMAL(data.width, data.digits));
  function.SetFunctionCallback([data](duckdb::DataChunk &args,
                                      duckdb::ExpressionState &,
                                      duckdb::Vector &result) {
    divide_decimals(args, result, data);
  });
}

/* A number with at least as many digits as ROUND(number, digits) shows */
static void resolve_with_scale(duckdb::ResolveScalarFunctionTypesInput &input)
{
  auto &function= input.GetBoundFunction();
  LogicalType type= input.GetArgument(0).GetReturnType();
  uint8_t width, scale;
  const auto digits= input.TryGetConstant(1);
  if (digits && !digits->IsNull() &&
      /* A sum of integers is a DECIMAL in MariaDB */
      (type.id() == duckdb::LogicalTypeId::HUGEINT ||
       type.id() == duckdb::LogicalTypeId::DECIMAL) &&
      type.GetDecimalProperties(width, scale))
  {
    const int wanted= std::min(digits->GetValue<int32_t>(), 38);
    /* A sum has 38 digits, but hardly in fact */
    if (wanted > scale && (width >= 38 || width - scale + wanted <= 38))
      type= LogicalType::DECIMAL(std::min(width - scale + wanted, 38), wanted);
  }
  if (type.id() == duckdb::LogicalTypeId::INTEGER_LITERAL)
    type= LogicalType::BIGINT;
  function.GetArguments()[0]= type;
  function.SetReturnType(type);
}

static void with_scale_func(duckdb::DataChunk &args, duckdb::ExpressionState &,
                            duckdb::Vector &result)
{
  keep_quotient();
  result.Reference(args.data[0]);
}

template <QuotientType TYPE>
static void add_quotient(duckdb::Catalog &catalog,
                         duckdb::CatalogTransaction transaction,
                         const char *name)
{
  duckdb::ScalarFunction function(
      {LogicalType::ANY, LogicalType::ANY, LogicalType::INTEGER},
      LogicalType::DOUBLE, quotient_func);
  function.SetResolveTypesCallback(resolve_quotient<TYPE>);
  function.SetFallible();
  add_function(catalog, transaction, name, std::move(function));
}

/* ----------------------------------------------------------------
   Products and types of DECIMAL
   ---------------------------------------------------------------- */

static bool has_quotient(const duckdb::Expression &expression)
{
  bool found= is_quotient(expression);
  duckdb::ExpressionIterator::EnumerateChildren(
      expression, [&](const duckdb::Expression &child) {
        found= found || has_quotient(child);
      });
  return found;
}

static duckdb::resolve_scalar_types_t resolve_decimal_product,
    resolve_decimal_sum, resolve_decimal_difference;

template <class OPERATION>
static void double_func(duckdb::DataChunk &args, duckdb::ExpressionState &,
                        duckdb::Vector &result)
{
  duckdb::BinaryExecutor::Execute<double, double, double>(
      args.data[0], args.data[1], result, args.size(), OPERATION());
}

/*
  Two of 38 digits have no room for a product or sum of quotients with all
  their digits. True if it is a DOUBLE for that reason.
*/
template <class OPERATION>
static bool calculate_as_double(duckdb::ResolveScalarFunctionTypesInput &input,
                                bool is_product)
{
  static constexpr int ENOUGH_INTEGER_DIGITS= 14;
  uint8_t width[2]= {0, 0}, scale[2]= {0, 0};
  bool quotients= false;
  for (int i= 0; i < 2; i++)
  {
    const auto &argument= input.GetArgument(i);
    argument.GetReturnType().GetDecimalProperties(width[i], scale[i]);
    quotients|= has_quotient(argument);
  }
  if (!quotients)
    return false;
  const int digits= is_product ? scale[0] + scale[1]
                               : std::max(scale[0], scale[1]);
  const int integer_digits=
      is_product ? width[0] - scale[0] + width[1] - scale[1]
                 : std::max(width[0] - scale[0], width[1] - scale[1]) + 1;
  const int needed= UseDecimalPlan::current().double_quotients
                        ? integer_digits
                        : std::min(integer_digits, ENOUGH_INTEGER_DIGITS);
  if (digits + needed <= 38)
    return false;
  if (is_product && width[0] && width[1] &&
      UseDecimalPlan::current().checking_query &&
      integer_digits + shown_digits(input.GetArgument(0)) +
              shown_digits(input.GetArgument(1)) >
          38)
    throw duckdb::BinderException("the product needs more than 38 digits");
  auto &function= input.GetBoundFunction();
  for (auto &argument : function.GetArguments())
    argument= LogicalType::DOUBLE;
  function.SetReturnType(LogicalType::DOUBLE);
  function.SetStatisticsCallback(nullptr);
  function.SetFunctionCallback(double_func<OPERATION>);
  return true;
}

/*
  DuckDB gives a product of two numbers of up to 18 digits 18 digits, too, and
  an error if it has more: 99999.99 * 100 * 17.50 * 1234.5678.
*/
static void resolve_product(duckdb::ResolveScalarFunctionTypesInput &input)
{
  if (calculate_as_double<std::multiplies<double>>(input, true))
    return;
  resolve_decimal_product(input);
  auto &function= input.GetBoundFunction();
  const LogicalType type= function.GetReturnType();
  if (UseDecimalPlan::current().short_products || type.InternalType() != duckdb::PhysicalType::INT64)
    return;
  int needed= 0;
  for (const auto &argument : input.GetArgumentTypes())
  {
    uint8_t width= 0, scale= 0;
    argument.GetDecimalProperties(width, scale);
    needed+= width;
  }
  if (needed <= duckdb::DecimalType::GetWidth(type))
    return;
  function.SetReturnType(LogicalType::DECIMAL(
      std::min(needed, 38), duckdb::DecimalType::GetScale(type)));
  function.SetStatisticsCallback(nullptr);
  function.SetFunctionCallback([](duckdb::DataChunk &args,
                                  duckdb::ExpressionState &,
                                  duckdb::Vector &result) {
    duckdb::BinaryExecutor::Execute<int64_t, int64_t, duckdb::hugeint_t>(
        args.data[0], args.data[1], result, args.size(),
        [](int64_t a, int64_t b) {
          const __int128 product= (__int128) a * b;
          return duckdb::hugeint_t((int64_t) (product >> 64),
                                   (uint64_t) product);
        });
  });
}

static void resolve_sum(duckdb::ResolveScalarFunctionTypesInput &input)
{
  for (int i= 0; i < 2; i++)
  {
    const auto &number= input.GetArgument(i);
    const auto &other= input.GetArgument(1 - i);
    uint8_t width, scale, other_width, other_scale;
    if (number.GetReturnType().id() != duckdb::LogicalTypeId::DECIMAL ||
        !number.GetReturnType().GetDecimalProperties(width, scale) ||
        !other.GetReturnType().GetDecimalProperties(other_width, other_scale))
      continue;
    if (other.GetExpressionClass() == duckdb::ExpressionClass::BOUND_CONSTANT &&
        other.GetReturnType().id() == duckdb::LogicalTypeId::INTEGER &&
        is_quotient(number))
    {
      const auto &value= other.Cast<duckdb::BoundConstantExpression>().GetValue();
      if (value.IsNull())
        continue;
      const auto magnitude= std::abs(value.GetValue<int64_t>());
      while (other_width > 1 &&
             magnitude < (int64_t) powers_of_ten()[other_width - 1])
        other_width--;
    }
    else if (other_scale <= scale)
      continue;
    const int digits= std::max(scale, other_scale);
    const int needed= digits + std::max(width - scale, other_width - other_scale) + 1;
    if (needed > 18 || needed <= 9)
      continue;
    auto &function= input.GetBoundFunction();
    const auto type= LogicalType::DECIMAL(needed, digits);
    const int64_t factor= (int64_t) powers_of_ten()[digits - scale];
    function.GetArguments()[i]= LogicalType::DECIMAL(std::max<int>(10, width), scale);
    function.GetArguments()[1 - i]= type;
    function.SetReturnType(type);
    function.SetStatisticsCallback(nullptr);
    if (other.GetExpressionClass() == duckdb::ExpressionClass::BOUND_CONSTANT &&
        !other.Cast<duckdb::BoundConstantExpression>().GetValue().IsNull())
    {
      const auto value= other.Cast<duckdb::BoundConstantExpression>()
                            .GetValue().DefaultCastAs(type).GetValueUnsafe<int64_t>();
      function.SetFunctionCallback([i, factor, value](duckdb::DataChunk &args,
                                                      duckdb::ExpressionState &,
                                                      duckdb::Vector &result) {
        duckdb::UnaryExecutor::Execute<int64_t, int64_t>(
            args.data[i], result, args.size(),
            [factor, value](int64_t a) { return a * factor + value; });
      });
      return;
    }
    function.SetFunctionCallback([i, factor](duckdb::DataChunk &args,
                                             duckdb::ExpressionState &,
                                             duckdb::Vector &result) {
      duckdb::BinaryExecutor::Execute<int64_t, int64_t, int64_t>(
          args.data[i], args.data[1 - i], result, args.size(),
          [factor](int64_t a, int64_t b) { return a * factor + b; });
    });
    return;
  }
  if (!calculate_as_double<std::plus<double>>(input, false))
    resolve_decimal_sum(input);
}

static void resolve_difference(duckdb::ResolveScalarFunctionTypesInput &input)
{
  if (!calculate_as_double<std::minus<double>>(input, false))
    resolve_decimal_difference(input);
}

/* Puts resolve in place of what the DECIMAL variant of an operator has */
static void replace_operator(duckdb::Catalog &catalog,
                             duckdb::CatalogTransaction transaction,
                             const char *name,
                             duckdb::resolve_scalar_types_t resolve,
                             duckdb::resolve_scalar_types_t &old)
{
  auto &schema=
      catalog.GetSchema(transaction, duckdb::Identifier(DEFAULT_SCHEMA));
  auto entry=
      schema.GetEntry(transaction, duckdb::CatalogType::SCALAR_FUNCTION_ENTRY,
                      duckdb::Identifier(name));
  if (!entry)
    throw duckdb::InternalException("function %s is missing", name);
  duckdb::ScalarFunctionSet set{duckdb::Identifier(name)};
  for (const auto &known :
       entry->Cast<duckdb::ScalarFunctionCatalogEntry>().functions.functions)
  {
    duckdb::ScalarFunction function(*known);
    if (function.GetReturnType().id() == duckdb::LogicalTypeId::DECIMAL &&
        function.GetSignature().GetParameterCount() == 2)
    {
      old= function.GetResolveTypesCallback();
      function.SetResolveTypesCallback(resolve);
    }
    set.AddFunction(std::move(function));
  }
  duckdb::CreateScalarFunctionInfo info(std::move(set));
  info.on_conflict= duckdb::OnCreateConflict::REPLACE_ON_CONFLICT;
  catalog.CreateFunction(transaction, info);
}

/* Takes digits off the end of a DECIMAL */
static void round_long(duckdb::Vector &numbers, duckdb::Vector &result,
                       duckdb::idx_t count, int digits)
{
  const uint128 power= powers_of_ten()[digits];
  duckdb::UnaryExecutor::Execute<duckdb::hugeint_t, duckdb::hugeint_t>(
      numbers, result, count, [&](duckdb::hugeint_t value) {
        const uint128 number= magnitude(value);
        uint128 rounded= number / power;
        rounded+= number - rounded * power >= power / 2;
        const duckdb::hugeint_t positive((int64_t) (rounded >> 64),
                                         (uint64_t) rounded);
        return value.upper < 0 ? -positive : positive;
      });
}

/* The digits that MariaDB shows of a number, see MARIADB_SHOWN */
static void resolve_shown(duckdb::ResolveScalarFunctionTypesInput &input)
{
  auto &function= input.GetBoundFunction();
  const auto &argument= input.GetArgument(0);
  const LogicalType type= argument.GetReturnType();
  function.GetArguments()[0]= type;
  function.SetReturnType(type);
  function.SetFunctionCallback([](duckdb::DataChunk &args,
                                  duckdb::ExpressionState &,
                                  duckdb::Vector &result) {
    keep_quotient();
    result.Reference(args.data[0]);
  });
  const int digits= shown_digits(argument);
  if (digits == UNKNOWN_DIGITS || !has_quotient(argument))
    return;
  if (type.id() == duckdb::LogicalTypeId::DOUBLE)
  {
    function.SetFunctionCallback([digits](duckdb::DataChunk &args,
                                          duckdb::ExpressionState &,
                                          duckdb::Vector &result) {
      keep_quotient();
      duckdb::UnaryExecutor::Execute<double, double>(
          args.data[0], result, args.size(), [&](double value) {
            return round_to<exact_round>(value, digits);
          });
    });
    return;
  }
  uint8_t width, scale;
  if (!type.GetDecimalProperties(width, scale) || digits >= scale)
    return;
  const int cut= scale - digits;
  function.GetArguments()[0]= LogicalType::DECIMAL(38, scale);
  function.SetReturnType(LogicalType::DECIMAL(
      std::min(std::max(width - cut + 1, std::max(digits, 19)), 38), digits));
  function.SetFunctionCallback([cut](duckdb::DataChunk &args,
                                     duckdb::ExpressionState &,
                                     duckdb::Vector &result) {
    keep_quotient();
    round_long(args.data[0], result, args.size(), cut);
  });
}

static void resolve_truncate(duckdb::ResolveScalarFunctionTypesInput &input)
{
  auto &function= input.GetBoundFunction();
  const auto &argument= input.GetArgument(0);
  const LogicalType type= argument.GetReturnType();
  uint8_t width, scale;
  if (!type.GetDecimalProperties(width, scale))
    throw duckdb::BinderException("TRUNCATE() of a number that is not exact");
  const int digits=
      std::max(input.GetNonNullConstant(1).GetValue<int32_t>(), -38);
  function.GetArguments()[0]=
      scale ? LogicalType::DECIMAL(38, scale) : LogicalType::HUGEINT;
  const int shown= std::min(std::max(digits, 0), (int) scale);
  function.SetReturnType(
      type.IsIntegral()
          ? LogicalType::HUGEINT
          : LogicalType::DECIMAL(
                std::min(std::max(width - scale + shown, 19), 38), shown));
  /* What goes off, and the zeros that take its place */
  const int cut= std::min(scale - std::min(digits, (int) scale), 38);
  const int zeros= cut - (scale - shown);
  function.SetFunctionCallback([cut, zeros](duckdb::DataChunk &args,
                                            duckdb::ExpressionState &,
                                            duckdb::Vector &result) {
    keep_quotient();
    const uint128 power= powers_of_ten()[cut], fill= powers_of_ten()[zeros];
    duckdb::UnaryExecutor::Execute<duckdb::hugeint_t, duckdb::hugeint_t>(
        args.data[0], result, args.size(), [&](duckdb::hugeint_t value) {
          const uint128 number= magnitude(value) / power * fill;
          const duckdb::hugeint_t positive((int64_t) (number >> 64),
                                           (uint64_t) number);
          return value.upper < 0 ? -positive : positive;
        });
  });
}

static void resolve_round_long(duckdb::ResolveScalarFunctionTypesInput &input)
{
  auto &function= input.GetBoundFunction();
  const LogicalType type= input.GetArgument(0).GetReturnType();
  const int digits= input.GetNonNullConstant(1).GetValue<int32_t>();
  const int cut= duckdb::DecimalType::GetScale(type) - digits;
  function.GetArguments()[0]= type;
  function.SetReturnType(
      LogicalType::DECIMAL(duckdb::DecimalType::GetWidth(type), digits));
  function.SetFunctionCallback([cut](duckdb::DataChunk &args,
                                     duckdb::ExpressionState &,
                                     duckdb::Vector &result) {
    round_long(args.data[0], result, args.size(), cut);
  });
}

/*
  The type of CASE, UNION and others for two DECIMALs. DuckDB takes digits after
  the point off if both do not fit into 38: CASE of ROUND(sum, 2) and 2.675 had
  2.68. Of numbers with many digits on both sides 18 stay after the point, and a
  number that has no room is an error.
*/
static const duckdb::CombineTypesRule COMMON_DECIMAL= {
    [](const LogicalType &left, const LogicalType &right) {
      return left.id() == duckdb::LogicalTypeId::DECIMAL &&
             right.id() == left.id() && left.GetAlias().empty() &&
             right.GetAlias().empty();
    },
    [](duckdb::LogicalTypeResolver &, const LogicalType &left,
       const LogicalType &right, LogicalType &result) {
      using duckdb::DecimalType;
      const int integer_digits=
          std::max(DecimalType::GetWidth(left) - DecimalType::GetScale(left),
                   DecimalType::GetWidth(right) - DecimalType::GetScale(right));
      const int scale= std::min<int>(
          std::max(DecimalType::GetScale(left), DecimalType::GetScale(right)),
          std::max(38 - integer_digits, DIGITS_OF_PART));
      result= LogicalType::DECIMAL(std::min(integer_digits + scale, 38), scale);
      return true;
    }};

/* ----------------------------------------------------------------
   Casts
   ---------------------------------------------------------------- */

struct ExactToDecimal
{
  template <class SOURCE, class RESULT>
  static bool Operation(SOURCE input, RESULT &result,
                        duckdb::CastParameters &parameters, uint8_t width,
                        uint8_t scale)
  {
    return duckdb::TryCastToDecimal::Operation<double, RESULT>(
        round_to<exact_round>(input, scale), result, parameters, width, scale);
  }
};

template <class T>
static duckdb::BoundCastInfo cast_to_decimal()
{
  return duckdb::BoundCastInfo(
      [](duckdb::Vector &source, duckdb::Vector &result, duckdb::idx_t count,
         duckdb::CastParameters &parameters) {
        const auto &type= result.GetType();
        return duckdb::VectorCastHelpers::TemplatedDecimalCast<
            double, T, ExactToDecimal>(
            source, result, count, parameters,
            duckdb::DecimalType::GetWidth(type),
            duckdb::DecimalType::GetScale(type));
      });
}

static duckdb::BoundCastInfo bind_cast_to_decimal(duckdb::BindCastInput &,
                                                  const LogicalType &,
                                                  const LogicalType &target)
{
  switch (target.InternalType())
  {
  case duckdb::PhysicalType::INT16:
    return cast_to_decimal<int16_t>();
  case duckdb::PhysicalType::INT32:
    return cast_to_decimal<int32_t>();
  case duckdb::PhysicalType::INT64:
    return cast_to_decimal<int64_t>();
  default:
    return cast_to_decimal<duckdb::hugeint_t>();
  }
}

template <double (*ROUND)(double)>
static bool cast_to_bigint(duckdb::Vector &source, duckdb::Vector &result,
                           duckdb::idx_t count,
                           duckdb::CastParameters &parameters)
{
  duckdb::Vector rounded(LogicalType::DOUBLE, count);
  duckdb::UnaryExecutor::Execute<double, double>(source, rounded, count, ROUND);
  return duckdb::VectorCastHelpers::TryCastLoop<double, int64_t,
                                                duckdb::NumericTryCast>(
      rounded, result, count, parameters);
}

static duckdb::BoundCastInfo bind_cast_to_bigint(duckdb::BindCastInput &,
                                                 const LogicalType &,
                                                 const LogicalType &)
{
  return duckdb::BoundCastInfo(&cast_to_bigint<exact_round>);
}

/* 1 and 1e20, not 1.0 and 100000000000000000000.0 */
template <class T, my_gcvt_arg_type TYPE>
static bool number_to_text(duckdb::Vector &source, duckdb::Vector &result,
                           duckdb::idx_t count, duckdb::CastParameters &)
{
  duckdb::UnaryExecutor::Execute<T, duckdb::string_t>(
      source, result, count, [&](T value) {
        char text[FLOATING_POINT_BUFFER];
        size_t length;
        const double magnitude= std::fabs((double) value);
        /* The same digits, several times faster. Others may have an exponent. */
        if (TYPE == MY_GCVT_ARG_DOUBLE && magnitude >= 1e-4 && magnitude < 1e15)
          length= std::to_chars(text, text + sizeof(text), value,
                                std::chars_format::fixed)
                      .ptr -
                  text;
        else
          length= my_gcvt(value, TYPE, sizeof(text) - 1, text, nullptr);
        return duckdb::StringVector::AddString(result, text, length);
      });
  return true;
}

/* Gives the aggregate for DOUBLE the implementation of a more exact one */
static void replace_aggregate(duckdb::Catalog &catalog,
                              duckdb::CatalogTransaction transaction,
                              const char *name, const char *exact_name)
{
  auto &schema=
      catalog.GetSchema(transaction, duckdb::Identifier(DEFAULT_SCHEMA));
  auto functions= [&](const char *function) -> duckdb::AggregateFunctionSet & {
    auto entry= schema.GetEntry(transaction,
                                duckdb::CatalogType::AGGREGATE_FUNCTION_ENTRY,
                                duckdb::Identifier(function));
    if (!entry)
      throw duckdb::InternalException("function %s is missing", function);
    return entry->Cast<duckdb::AggregateFunctionCatalogEntry>().functions;
  };
  duckdb::AggregateFunctionSet exact{duckdb::Identifier(name)};
  for (auto &function : functions(exact_name).functions)
    exact.AddFunction(function);
  duckdb::AggregateFunctionSet set= functions(name);
  set.MergeFunctionSet(std::move(exact), true);
  duckdb::CreateAggregateFunctionInfo info(std::move(set));
  info.on_conflict= duckdb::OnCreateConflict::REPLACE_ON_CONFLICT;
  catalog.CreateFunction(transaction, info);
}

void register_mariadb_rounding(duckdb::DatabaseInstance &db)
{
  auto &catalog= duckdb::Catalog::GetSystemCatalog(db);
  auto transaction= duckdb::CatalogTransaction::GetSystemTransaction(db);
  register_rounding_functions(catalog, transaction);
  add_quotient<QuotientType::PART>(catalog, transaction, MARIADB_QUOTIENT);
  add_quotient<QuotientType::PART>(catalog, transaction, MARIADB_FULL_QUOTIENT);
  add_quotient<QuotientType::SHOWN>(catalog, transaction,
                                    MARIADB_EXACT_QUOTIENT);
  duckdb::ScalarFunction with_scale({LogicalType::ANY, LogicalType::INTEGER},
                                    LogicalType::ANY, with_scale_func);
  with_scale.SetResolveTypesCallback(resolve_with_scale);
  add_function(catalog, transaction, MARIADB_WITH_SCALE, std::move(with_scale));
  replace_aggregate(catalog, transaction, "sum", "fsum");
  replace_aggregate(catalog, transaction, "avg", "favg");
  replace_operator(catalog, transaction, "*", resolve_product,
                   resolve_decimal_product);
  replace_operator(catalog, transaction, "+", resolve_sum,
                   resolve_decimal_sum);
  replace_operator(catalog, transaction, "-", resolve_difference,
                   resolve_decimal_difference);
  duckdb::ScalarFunction shown({LogicalType::ANY}, LogicalType::ANY,
                               quotient_func);
  shown.SetResolveTypesCallback(resolve_shown);
  add_function(catalog, transaction, MARIADB_SHOWN, std::move(shown));
  duckdb::ScalarFunction round_long({LogicalType::ANY, LogicalType::INTEGER},
                                    LogicalType::ANY, quotient_func);
  round_long.SetResolveTypesCallback(resolve_round_long);
  add_function(catalog, transaction, MARIADB_ROUND_LONG, std::move(round_long));
  duckdb::ScalarFunction truncate({LogicalType::ANY, LogicalType::INTEGER},
                                  LogicalType::ANY, quotient_func);
  truncate.SetResolveTypesCallback(resolve_truncate);
  add_function(catalog, transaction, MARIADB_TRUNCATE, std::move(truncate));
  auto &casts= duckdb::CastFunctionSet::Get(db);
  casts.RegisterCombineTypesRule(COMMON_DECIMAL);
  casts.RegisterCastFunction(
      LogicalType::DOUBLE, LogicalType(duckdb::LogicalTypeId::DECIMAL),
      bind_cast_to_decimal);
  casts.RegisterCastFunction(LogicalType::DOUBLE, LogicalType::BIGINT,
                             bind_cast_to_bigint);
  casts.RegisterCastFunction(
      LogicalType::DOUBLE, LogicalType::VARCHAR,
      duckdb::BoundCastInfo(&number_to_text<double, MY_GCVT_ARG_DOUBLE>));
  casts.RegisterCastFunction(
      LogicalType::FLOAT, LogicalType::VARCHAR,
      duckdb::BoundCastInfo(&number_to_text<float, MY_GCVT_ARG_FLOAT>));
}

} // namespace myduck
