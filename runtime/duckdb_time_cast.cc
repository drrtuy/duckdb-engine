#include <my_global.h>

#undef UNKNOWN

#include "duckdb.hpp"
#include "duckdb_time_cast.h"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/common/operator/cast_operators.hpp"
#include "duckdb/common/operator/string_cast.hpp"
#include "duckdb/common/types/time.hpp"
#include "duckdb/function/cast/cast_function_set.hpp"
#include "duckdb/function/cast/vector_cast_helpers.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/optimizer/optimizer_extension.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"

#include <cinttypes>

namespace myduck
{

static bool is_time_of_day(duckdb::dtime_t time)
{
  return time.value >= 0 && time.value <= duckdb::Interval::MICROS_PER_DAY;
}

std::string long_time_to_text(duckdb::dtime_t time)
{
  const uint64_t us= time.value < 0 ? -static_cast<uint64_t>(time.value)
                                    : static_cast<uint64_t>(time.value);
  const uint64_t seconds= us / 1000000;
  char text[64];
  int length= snprintf(text, sizeof(text),
                       "%s%02" PRIu64 ":%02" PRIu64 ":%02" PRIu64 ".%06" PRIu64,
                       time.value < 0 ? "-" : "", seconds / 3600,
                       seconds / 60 % 60, seconds % 60, us % 1000000);
  if (us % 1000000 == 0)
    length-= 7;
  else
    while (text[length - 1] == '0')
      length--;
  return std::string(text, length);
}

struct TimeToText
{
  template <class SOURCE>
  static duckdb::string_t Operation(SOURCE time,
                                    duckdb::StringHeap &heap)
  {
    return is_time_of_day(time)
               ? duckdb::StringCast::Operation<duckdb::dtime_t>(time, heap)
               : heap.AddString(long_time_to_text(time));
  }
};

static bool parse_long_time(const char *text, size_t length,
                            duckdb::dtime_t &result)
{
  const char *position= text, *end= text + length;
  auto number= [&](size_t max_digits, int64_t &value) {
    const char *start= position;
    value= 0;
    while (position < end && size_t(position - start) < max_digits &&
           *position >= '0' && *position <= '9')
      value= value * 10 + (*position++ - '0');
    return size_t(position - start);
  };
  auto separator= [&](char c) {
    if (position == end || *position != c)
      return false;
    position++;
    return true;
  };

  const bool negative= separator('-');
  int64_t hours, minutes, seconds, fraction= 0;
  if (!number(3, hours) || !separator(':') || number(2, minutes) != 2 ||
      !separator(':') || number(2, seconds) != 2)
    return false;
  if (separator('.'))
  {
    size_t digits= number(6, fraction);
    if (!digits)
      return false;
    for (; digits < 6; digits++)
      fraction*= 10;
  }
  if (position != end || minutes > 59 || seconds > 59)
    return false;
  const int64_t us=
      ((hours * 60 + minutes) * 60 + seconds) * 1000000 + fraction;
  if (us > max_mariadb_time_us)
    return false;
  result= duckdb::dtime_t(negative ? -us : us);
  return true;
}

struct TextToTime
{
  template <class SOURCE, class RESULT>
  static bool Operation(SOURCE input, RESULT &result,
                        duckdb::CastParameters &parameters)
  {
    return parse_long_time(input.GetData(), input.GetSize(), result) ||
           duckdb::TryCastErrorMessage::Operation<SOURCE, RESULT>(
               input, result, parameters);
  }
};

static bool time_to_json(duckdb::Vector &source, duckdb::Vector &result,
                         duckdb::idx_t count, duckdb::CastParameters &)
{
  duckdb::UnaryExecutor::Execute<duckdb::dtime_t, duckdb::string_t>(
      source, result, count, [&](duckdb::dtime_t time) {
        auto &heap= duckdb::StringVector::GetStringHeap(result);
        const auto text= TimeToText::Operation(time, heap);
        return heap.AddString("\"" + text.GetString() + "\"");
      });
  return true;
}

static bool time_without_sign(duckdb::Vector &source, duckdb::Vector &result,
                              duckdb::idx_t count, duckdb::CastParameters &)
{
  duckdb::UnaryExecutor::Execute<duckdb::dtime_t, duckdb::dtime_t>(
      source, result, count, [](duckdb::dtime_t time) {
        return duckdb::dtime_t(time.value < 0 ? -time.value : time.value);
      });
  return true;
}

static duckdb::unique_ptr<duckdb::Expression>
unsigned_time(duckdb::FunctionBindExpressionInput &input)
{
  auto &argument= input.children[0];
  if (argument->GetReturnType().id() != duckdb::LogicalTypeId::TIME)
    return std::move(argument);
  return duckdb::BoundCastExpression::Create(
      std::move(argument), duckdb::LogicalType::TIME,
      duckdb::BoundCastInfo(time_without_sign));
}

static bool prepare_times(duckdb::ClientContext &context,
                          duckdb::unique_ptr<duckdb::Expression> &expr)
{
  bool has_time=
      expr->GetReturnType().id() == duckdb::LogicalTypeId::TIME;
  duckdb::ExpressionIterator::EnumerateChildren(
      *expr, [&](duckdb::unique_ptr<duckdb::Expression> &child) {
        has_time|= prepare_times(context, child);
      });
  if (duckdb::BoundCastExpression::IsCast(*expr))
  {
    auto &cast= expr->Cast<duckdb::BoundFunctionExpression>();
    if (duckdb::BoundCastExpression::SourceType(cast).id() ==
            duckdb::LogicalTypeId::TIME &&
        cast.GetReturnType().IsJSONType())
      duckdb::BoundCastExpression::GetBoundCastMutable(cast)=
          duckdb::BoundCastInfo(time_to_json);
  }
  else if (expr->GetExpressionClass() ==
           duckdb::ExpressionClass::BOUND_FUNCTION)
  {
    auto &function= expr->Cast<duckdb::BoundFunctionExpression>();
    if (function.Function().GetName().GetIdentifierName().find("json") !=
        std::string::npos)
      for (auto &child : function.GetChildrenMutable())
        if (child->GetReturnType().id() == duckdb::LogicalTypeId::TIME)
          child= duckdb::BoundCastExpression::AddCastToType(
              context, std::move(child), duckdb::LogicalType::VARCHAR);
  }
  if (has_time && !expr->HasAlias())
    expr->SetAlias(duckdb::Identifier("time"));
  return has_time;
}

static void prepare_times(duckdb::OptimizerExtensionInput &input,
                            duckdb::unique_ptr<duckdb::LogicalOperator> &plan)
{
  for (auto &child : plan->children)
    prepare_times(input, child);
  duckdb::LogicalOperatorVisitor::EnumerateExpressions(
      *plan, [&](duckdb::unique_ptr<duckdb::Expression> *expr) {
        prepare_times(input.context, *expr);
      });
}

void register_mariadb_casts(duckdb::DatabaseInstance &db)
{
  using duckdb::LogicalType;
  auto &casts= duckdb::CastFunctionSet::Get(db);
  casts.RegisterCastFunction(
      LogicalType::VARCHAR, LogicalType::TIME,
      duckdb::BoundCastInfo(
          &duckdb::VectorCastHelpers::TryCastErrorLoop<
              duckdb::string_t, duckdb::dtime_t, TextToTime>));
  casts.RegisterCastFunction(
      LogicalType::TIME, LogicalType::VARCHAR,
      duckdb::BoundCastInfo(
          &duckdb::VectorCastHelpers::StringCast<duckdb::dtime_t,
                                                 TimeToText>));
  duckdb::ScalarFunction function("mariadb_unsigned_time",
                                  {LogicalType::ANY}, LogicalType::ANY,
                                  nullptr);
  function.SetBindExpressionCallback(unsigned_time);
  duckdb::CreateScalarFunctionInfo info(std::move(function));
  info.on_conflict= duckdb::OnCreateConflict::ALTER_ON_CONFLICT;
  duckdb::Catalog::GetSystemCatalog(db).CreateFunction(
      duckdb::CatalogTransaction::GetSystemTransaction(db), info);
  duckdb::OptimizerExtension extension;
  extension.pre_optimize_function= prepare_times;
  duckdb::OptimizerExtension::Register(duckdb::DBConfig::GetConfig(db),
                                       extension);
}

} // namespace myduck
