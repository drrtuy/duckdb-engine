#include "mariadb_dialect.h"
#include "mariadb_statement.h"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/common/vector_operations/binary_executor.hpp"
#include "duckdb/function/function_set.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/common/enums/date_part_specifier.hpp"
#include "duckdb/optimizer/rule/date_trunc_simplification.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/operator_expression.hpp"
#include "duckdb/parser/peg/matcher.hpp"
#include "duckdb/parser/peg/parsed_grammar.hpp"
#include "duckdb/parser/peg/transformer/peg_transformer.hpp"

namespace myduck
{

duckdb::Value resolve_mariadb_user_variable(const std::string &name);

namespace
{

class MariadbUserVariableMatcher : public duckdb::AtomicMatcher
{
public:
  MariadbUserVariableMatcher() : duckdb::AtomicMatcher(duckdb::MatcherType::CUSTOM) {}

  duckdb::MatcherResult MatchAtomic(duckdb::MatchState &state) const override
  {
    auto &tokens= state.token_iterator;
    auto token= tokens.Current();
    if (!token || token->text != "@")
      return duckdb::MatcherResult::Failure();
    auto start= token->offset;
    auto end= start + token->length;
    tokens.Advance();
    token= tokens.Current();
    if (!token || token->offset != end || token->text.empty() ||
        token->text == "@" || token->unterminated)
      throw duckdb::ParserException(duckdb::QueryLocation(start),
                                    "Expected a MariaDB user variable name");
    std::string name;
    auto quote= token->text[0];
    if (quote == '\'' || quote == '`' || quote == '"')
    {
      auto &text= token->text;
      if (text.size() < 2 || text.back() != quote)
        throw duckdb::ParserException(duckdb::QueryLocation(start),
                                      "Unterminated MariaDB user variable name");
      for (size_t i= 1; i + 1 < text.size(); i++)
      {
        if (text[i] == '\\')
          throw duckdb::ParserException(duckdb::QueryLocation(start),
                                        "Unsupported user variable name escape");
        if (text[i] == quote)
        {
          if (i + 2 >= text.size() || text[i + 1] != quote)
            throw duckdb::ParserException(duckdb::QueryLocation(start),
                                          "Invalid user variable name quote");
          i++;
        }
        name+= text[i];
      }
      end= token->offset + token->length;
      tokens.Advance();
    }
    else
    {
      while (token && token->offset == end && !token->text.empty())
      {
        bool valid= true;
        for (unsigned char c : token->text)
          if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                (c >= '0' && c <= '9') || c == '_' || c == '$' ||
                c == '.' || c >= 128))
          {
            valid= false;
            break;
          }
        if (!valid)
          break;
        name+= token->text;
        end+= token->length;
        tokens.Advance();
        token= tokens.Current();
      }
      if (name.empty())
        throw duckdb::ParserException(duckdb::QueryLocation(start),
                                      "Invalid MariaDB user variable name");
    }
    token= tokens.Current();
    if (token && token->text == ":=")
      throw duckdb::ParserException(duckdb::QueryLocation(start),
                                    "MariaDB user variable assignments are unsupported");
    return state.AllocateParseResult<duckdb::IdentifierParseResult>(
        std::move(name), start, end - start);
  }

  duckdb::SuggestionType AddSuggestionInternal(duckdb::MatchState &) const override
  {
    return duckdb::SuggestionType::MANDATORY;
  }

  duckdb::string ToString() const override
  {
    return "MariaDB user variable";
  }
};

duckdb::arena_ptr<duckdb::TransformResultValue> finalize_user_variable(
    duckdb::PEGTransformer &transformer, duckdb::ParseResult &parse_result)
{
  auto &name= parse_result.Cast<duckdb::IdentifierParseResult>()
                  .identifier.GetIdentifierName();
  auto value= resolve_mariadb_user_variable(name);
  duckdb::unique_ptr<duckdb::ParsedExpression> result;
  auto constant= duckdb::ConstantExpression::FromValue(value);
  if (value.type().id() == duckdb::LogicalTypeId::SQLNULL ||
      value.type().id() == duckdb::LogicalTypeId::VARCHAR)
    result= duckdb::make_uniq<duckdb::OperatorExpression>(
        duckdb::ExpressionType::OPERATOR_COALESCE, std::move(constant));
  else
    result= duckdb::make_uniq<duckdb::CastExpression>(
        value.type(), std::move(constant));
  result->SetAlias(duckdb::Identifier("@" + name));
  result->SetQueryLocation(parse_result.GetLocation());
  return transformer.MakeResult<duckdb::unique_ptr<duckdb::ParsedExpression>>(
      std::move(result));
}

duckdb::arena_ptr<duckdb::TransformProcess> start_user_variable(
    duckdb::PEGTransformer &transformer, duckdb::ParseResult &parse_result)
{
  return transformer.MakeProcess<duckdb::FinalizeTransformProcess>(
      transformer, parse_result, finalize_user_variable);
}

template <class T>
uint64_t xor_unsigned(T value)
{
  return static_cast<uint64_t>(value);
}

uint64_t xor_unsigned(duckdb::hugeint_t value)
{
  if (value < duckdb::hugeint_t(INT64_MIN) ||
      value > duckdb::hugeint_t(0, UINT64_MAX))
    throw duckdb::OutOfRangeException("MariaDB XOR requires 64-bit integer operands");
  return value.lower;
}

template <class L, class R>
void xor_values(duckdb::DataChunk &args, duckdb::ExpressionState &,
                duckdb::Vector &result)
{
  duckdb::BinaryExecutor::Execute<L, R, uint64_t>(
      args.data[0], args.data[1], result,
      [](L left, R right) { return xor_unsigned(left) ^ xor_unsigned(right); });
}

template <class L>
duckdb::scalar_function_t xor_right_function(const duckdb::LogicalType &type)
{
  switch (type.id())
  {
  case duckdb::LogicalTypeId::BIGINT:
    return xor_values<L, int64_t>;
  case duckdb::LogicalTypeId::UBIGINT:
    return xor_values<L, uint64_t>;
  default:
    return xor_values<L, duckdb::hugeint_t>;
  }
}

void resolve_xor(duckdb::ResolveScalarFunctionTypesInput &input)
{
  auto &function= input.GetBoundFunction();
  auto &arguments= function.GetArguments();
  for (duckdb::idx_t i= 0; i < arguments.size(); i++)
  {
    switch (input.GetArgumentType(i).id())
    {
    case duckdb::LogicalTypeId::SQLNULL:
    case duckdb::LogicalTypeId::UNKNOWN:
    case duckdb::LogicalTypeId::BOOLEAN:
    case duckdb::LogicalTypeId::TINYINT:
    case duckdb::LogicalTypeId::SMALLINT:
    case duckdb::LogicalTypeId::INTEGER:
    case duckdb::LogicalTypeId::BIGINT:
      arguments[i]= duckdb::LogicalType::BIGINT;
      break;
    case duckdb::LogicalTypeId::UTINYINT:
    case duckdb::LogicalTypeId::USMALLINT:
    case duckdb::LogicalTypeId::UINTEGER:
    case duckdb::LogicalTypeId::UBIGINT:
      arguments[i]= duckdb::LogicalType::UBIGINT;
      break;
    case duckdb::LogicalTypeId::HUGEINT:
      arguments[i]= duckdb::LogicalType::HUGEINT;
      break;
    default:
      throw duckdb::BinderException("MariaDB XOR currently supports only integer operands");
    }
  }
  if (arguments[0].id() == duckdb::LogicalTypeId::HUGEINT ||
      arguments[1].id() == duckdb::LogicalTypeId::HUGEINT)
    function.SetFallible();
  switch (arguments[0].id())
  {
  case duckdb::LogicalTypeId::BIGINT:
    function.SetFunctionCallback(xor_right_function<int64_t>(arguments[1]));
    break;
  case duckdb::LogicalTypeId::UBIGINT:
    function.SetFunctionCallback(xor_right_function<uint64_t>(arguments[1]));
    break;
  default:
    function.SetFunctionCallback(xor_right_function<duckdb::hugeint_t>(arguments[1]));
    break;
  }
}

void initialize_xor(duckdb::PEGTransformer &transformer,
                    duckdb::GeneratedTransformProcess &process)
{
  auto &list= process.parse_result.Cast<duckdb::ListParseResult>();
  auto &optional= list.Child<duckdb::OptionalParseResult>(1);
  if (optional.HasResult())
  {
    auto tails= optional.GetResult().Cast<duckdb::RepeatParseResult>().GetChildren();
    process.ReserveChildSlots(1 + tails.size());
    for (duckdb::idx_t i= tails.size(); i > 0; i--)
      process.PushChild({transformer.GetRule("ExponentiationExpressionTail"),
                         tails[i - 1].get()}, i);
  }
  else
    process.ReserveChildSlots(1);
  process.PushChild({transformer.GetRule("CollateExpression"), list.GetChild(0)}, 0);
}

duckdb::arena_ptr<duckdb::TransformResultValue> finalize_xor(
    duckdb::PEGTransformer &transformer, duckdb::GeneratedTransformProcess &process)
{
  auto expression=
      process.TakeResult<duckdb::unique_ptr<duckdb::ParsedExpression>>(0);
  for (duckdb::idx_t i= 1; i < process.child_results.size(); i++)
  {
    auto tail= process.TakeResult<duckdb::BinaryExpressionTail>(i);
    duckdb::vector<duckdb::unique_ptr<duckdb::ParsedExpression>> children;
    children.push_back(std::move(expression));
    children.push_back(std::move(tail.expression));
    bool is_xor= tail.op == "^";
    auto name= is_xor
        ? duckdb::QualifiedName("system", "main", "__mariadb_bit_xor")
        : duckdb::QualifiedName(duckdb::Identifier(tail.op));
    auto result= duckdb::make_uniq<duckdb::FunctionExpression>(name, std::move(children));
    result->IsOperatorMutable()= !is_xor;
    expression= std::move(result);
  }
  return transformer.MakeResult<duckdb::unique_ptr<duckdb::ParsedExpression>>(
      std::move(expression));
}

duckdb::arena_ptr<duckdb::TransformProcess> start_xor(
    duckdb::PEGTransformer &transformer, duckdb::ParseResult &parse_result)
{
  static const duckdb::TransformFrameOps operations{
      "ExponentiationExpression", initialize_xor, finalize_xor, nullptr};
  return transformer.MakeProcess<duckdb::GeneratedTransformProcess>(
      transformer, duckdb::TransformInput(parse_result), operations);
}

/* | binds less than &, and & less than << and >>. In DuckDB they are equal. */
int bit_operator_level(const std::string &op)
{
  return op == "|" ? 1 : op == "&" ? 2 : 3;
}

void initialize_bitwise(duckdb::PEGTransformer &transformer,
                        duckdb::GeneratedTransformProcess &process)
{
  auto &list= process.parse_result.Cast<duckdb::ListParseResult>();
  auto &optional= list.Child<duckdb::OptionalParseResult>(1);
  duckdb::vector<duckdb::reference<duckdb::ParseResult>> tails;
  if (optional.HasResult())
    for (auto &tail :
         optional.GetResult().Cast<duckdb::RepeatParseResult>().GetChildren())
      tails.push_back(tail);
  process.ReserveChildSlots(1 + tails.size());
  for (duckdb::idx_t i= tails.size(); i > 0; i--)
    process.PushChild({transformer.GetRule("BitwiseExpressionTail"),
                       tails[i - 1].get()}, i);
  process.PushChild({transformer.GetRule("TildeExpression"), list.GetChild(0)},
                    0);
}

duckdb::arena_ptr<duckdb::TransformResultValue> finalize_bitwise(
    duckdb::PEGTransformer &transformer, duckdb::GeneratedTransformProcess &process)
{
  duckdb::vector<duckdb::unique_ptr<duckdb::ParsedExpression>> values;
  std::vector<std::string> operators;
  auto apply_last= [&]() {
    duckdb::vector<duckdb::unique_ptr<duckdb::ParsedExpression>> children;
    auto right= std::move(values.back());
    values.pop_back();
    children.push_back(std::move(values.back()));
    children.push_back(std::move(right));
    auto result= duckdb::make_uniq<duckdb::FunctionExpression>(
        duckdb::Identifier(operators.back()), std::move(children));
    result->IsOperatorMutable()= true;
    values.back()= std::move(result);
    operators.pop_back();
  };
  values.push_back(
      process.TakeResult<duckdb::unique_ptr<duckdb::ParsedExpression>>(0));
  for (duckdb::idx_t i= 1; i < process.child_results.size(); i++)
  {
    auto tail= process.TakeResult<duckdb::BinaryExpressionTail>(i);
    while (!operators.empty() && bit_operator_level(operators.back()) >=
                                     bit_operator_level(tail.op))
      apply_last();
    operators.push_back(tail.op);
    values.push_back(std::move(tail.expression));
  }
  while (!operators.empty())
    apply_last();
  return transformer.MakeResult<duckdb::unique_ptr<duckdb::ParsedExpression>>(
      std::move(values[0]));
}

duckdb::arena_ptr<duckdb::TransformProcess> start_bitwise(
    duckdb::PEGTransformer &transformer, duckdb::ParseResult &parse_result)
{
  static const duckdb::TransformFrameOps operations{
      "BitwiseExpression", initialize_bitwise, finalize_bitwise, nullptr};
  return transformer.MakeProcess<duckdb::GeneratedTransformProcess>(
      transformer, duckdb::TransformInput(parse_result), operations);
}

/* '1.9' and all other text but plain integers */
bool is_rounded_text(const duckdb::ParsedExpression &constant)
{
  const auto &literal=
      constant.Cast<duckdb::ConstantExpression>().GetLiteral();
  return literal.kind == duckdb::LiteralKind::STRING &&
         (literal.text.empty() || literal.text.size() > 18 ||
          literal.text.find_first_not_of("0123456789") != std::string::npos);
}

void initialize_convert(duckdb::PEGTransformer &,
                        duckdb::GeneratedTransformProcess &process)
{
  auto &list= process.parse_result.Cast<duckdb::ListParseResult>();
  process.ReserveChildSlots(2);
  process.PushChild(list.GetChild(4), 1);
  process.PushChild(list.GetChild(2), 0);
}

duckdb::arena_ptr<duckdb::TransformResultValue> finalize_convert(
    duckdb::PEGTransformer &transformer,
    duckdb::GeneratedTransformProcess &process)
{
  auto expression=
      process.TakeResult<duckdb::unique_ptr<duckdb::ParsedExpression>>(0);
  auto type= process.TakeResult<duckdb::LogicalType>(1);
  /* SIGNED, INT and UNSIGNED have 64 bits */
  const std::string name= duckdb::StringUtil::Lower(type.ToString());
  if (name == "unsigned")
  {
    duckdb::vector<duckdb::unique_ptr<duckdb::ParsedExpression>> children;
    children.push_back(std::move(expression));
    return transformer
        .MakeResult<duckdb::unique_ptr<duckdb::ParsedExpression>>(
            duckdb::make_uniq<duckdb::FunctionExpression>(
                "mariadb_bits", std::move(children)));
  }
  const bool constant=
      expression->GetExpressionClass() == duckdb::ExpressionClass::CONSTANT;
  if (name == "signed" || name == "int" || name == "integer")
  {
    type= duckdb::LogicalType::BIGINT;
    /* '1.9' is 1; DuckDB rounds it when it reads the query */
    if (constant && is_rounded_text(*expression))
    {
      duckdb::vector<duckdb::unique_ptr<duckdb::ParsedExpression>> arguments;
      arguments.push_back(std::move(expression));
      expression= duckdb::make_uniq<duckdb::FunctionExpression>(
          "mariadb_text_to_bigint", std::move(arguments));
    }
  }
  duckdb::unique_ptr<duckdb::ParsedExpression> result=
      duckdb::make_uniq<duckdb::CastExpression>(type, std::move(expression));
  /* CHAR(7) cuts the text off; DuckDB ignores the length */
  const size_t length= name.find("char(");
  if (length != std::string::npos)
  {
    duckdb::vector<duckdb::unique_ptr<duckdb::ParsedExpression>> arguments;
    arguments.push_back(std::move(result));
    arguments.push_back(duckdb::ConstantExpression::Integer(
        std::strtoll(name.c_str() + length + 5, nullptr, 10)));
    result= duckdb::make_uniq<duckdb::FunctionExpression>(
        "left", std::move(arguments));
  }
  bool numeric= type.IsNumeric();
  for (const char *numeric_name : {"decimal", "numeric", "double", "float"})
    numeric|= duckdb::StringUtil::StartsWith(name, numeric_name);
  /* Around a constant loses_text() would not see CAST('infinity' AS DATE) */
  if (numeric || !constant)
  {
    duckdb::vector<duckdb::unique_ptr<duckdb::ParsedExpression>> children;
    children.push_back(std::move(result));
    result= duckdb::make_uniq<duckdb::FunctionExpression>(
        MARIADB_CAST_MARKER, std::move(children));
  }
  return transformer.MakeResult<duckdb::unique_ptr<duckdb::ParsedExpression>>(
      std::move(result));
}

duckdb::arena_ptr<duckdb::TransformProcess> start_convert(
    duckdb::PEGTransformer &transformer, duckdb::ParseResult &parse_result)
{
  static const duckdb::TransformFrameOps operations{
      "MariadbConvertExpression", initialize_convert, finalize_convert, nullptr};
  return transformer.MakeProcess<duckdb::GeneratedTransformProcess>(
      transformer, duckdb::TransformInput(parse_result), operations);
}

/* EXTRACT(WEEK FROM date) is WEEK(date), so MICROSECOND */
void initialize_extract(duckdb::PEGTransformer &,
                        duckdb::GeneratedTransformProcess &process)
{
  auto &list= process.parse_result.Cast<duckdb::ListParseResult>();
  process.ReserveChildSlots(1);
  process.PushChild(list.GetChild(4), 0);
}

template <bool WEEK>
duckdb::arena_ptr<duckdb::TransformResultValue> finalize_extract(
    duckdb::PEGTransformer &transformer,
    duckdb::GeneratedTransformProcess &process)
{
  duckdb::vector<duckdb::unique_ptr<duckdb::ParsedExpression>> children;
  children.push_back(
      process.TakeResult<duckdb::unique_ptr<duckdb::ParsedExpression>>(0));
  return transformer.MakeResult<duckdb::unique_ptr<duckdb::ParsedExpression>>(
      duckdb::make_uniq<duckdb::FunctionExpression>(
          WEEK ? "week" : "microsecond", std::move(children)));
}

template <bool WEEK>
duckdb::arena_ptr<duckdb::TransformProcess> start_extract(
    duckdb::PEGTransformer &transformer, duckdb::ParseResult &parse_result)
{
  static const duckdb::TransformFrameOps operations{
      WEEK ? "MariadbExtractWeekExpression"
           : "MariadbExtractMicrosecondExpression",
      initialize_extract, finalize_extract<WEEK>, nullptr};
  return transformer.MakeProcess<duckdb::GeneratedTransformProcess>(
      transformer, duckdb::TransformInput(parse_result), operations);
}

/* INTERVAL n DAY with any expression; DuckDB wants parentheses around it */
void initialize_interval(duckdb::PEGTransformer &,
                         duckdb::GeneratedTransformProcess &process)
{
  auto &list= process.parse_result.Cast<duckdb::ListParseResult>();
  process.ReserveChildSlots(2);
  process.PushChild(list.GetChild(1), 0);
  process.PushChild(list.GetChild(2), 1);
}

/* What DuckDB makes of INTERVAL (n) DAY */
duckdb::arena_ptr<duckdb::TransformResultValue> finalize_interval(
    duckdb::PEGTransformer &transformer,
    duckdb::GeneratedTransformProcess &process)
{
  using duckdb::LogicalType;
  auto amount=
      process.TakeResult<duckdb::unique_ptr<duckdb::ParsedExpression>>(0);
  const auto unit= process.TakeResult<duckdb::DatePartSpecifier>(1);
  const std::string name=
      duckdb::DateTruncSimplificationRule::DatePartToFunc(unit);
  if (name.empty())
    throw duckdb::ParserException("this INTERVAL is left to MariaDB");
  auto call= [](const std::string &function,
                duckdb::unique_ptr<duckdb::ParsedExpression> argument) {
    duckdb::vector<duckdb::unique_ptr<duckdb::ParsedExpression>> children;
    children.push_back(std::move(argument));
    return duckdb::make_uniq<duckdb::FunctionExpression>(
        duckdb::Identifier(function), std::move(children));
  };
  /* INTERVAL 1.5 HOUR are two hours, but INTERVAL '1.5' HOUR is one */
  const bool is_number=
      amount->GetExpressionClass() == duckdb::ExpressionClass::CONSTANT &&
      amount->ToString().find('\'') == std::string::npos;
  duckdb::unique_ptr<duckdb::ParsedExpression> result=
      duckdb::make_uniq<duckdb::CastExpression>(LogicalType::DOUBLE,
                                                std::move(amount));
  if (unit != duckdb::DatePartSpecifier::SECOND)
    result= duckdb::make_uniq<duckdb::CastExpression>(
        unit == duckdb::DatePartSpecifier::HOUR ||
                unit == duckdb::DatePartSpecifier::MINUTE ||
                unit == duckdb::DatePartSpecifier::MICROSECONDS
            ? LogicalType::BIGINT
            : LogicalType::INTEGER,
        call(is_number ? "round" : "trunc", std::move(result)));
  return transformer.MakeResult<duckdb::unique_ptr<duckdb::ParsedExpression>>(
      call(name, std::move(result)));
}

duckdb::arena_ptr<duckdb::TransformProcess> start_interval(
    duckdb::PEGTransformer &transformer, duckdb::ParseResult &parse_result)
{
  static const duckdb::TransformFrameOps operations{
      "MariadbIntervalExpression", initialize_interval, finalize_interval,
      nullptr};
  return transformer.MakeProcess<duckdb::GeneratedTransformProcess>(
      transformer, duckdb::TransformInput(parse_result), operations);
}

/*
  GROUP_CONCAT( DISTINCT? expressions ORDER BY? SEPARATOR? ). It joins the text
  of all its expressions; DuckDB would take the second one for the separator.
*/
void initialize_group_concat(duckdb::PEGTransformer &transformer,
                             duckdb::GeneratedTransformProcess &process)
{
  auto &list= process.parse_result.Cast<duckdb::ListParseResult>();
  auto values= duckdb::PEGTransformerFactory::ExtractParseResultsFromList(list.GetChild(3));
  auto &order= list.Child<duckdb::OptionalParseResult>(4);
  process.ReserveChildSlots(values.size() + 1);
  if (order.HasResult())
    process.PushChild(order.GetResult(), 0);
  for (duckdb::idx_t i= values.size(); i > 0; i--)
    process.PushChild(values[i - 1].get(), i);
}

duckdb::arena_ptr<duckdb::TransformResultValue> finalize_group_concat(
    duckdb::PEGTransformer &transformer,
    duckdb::GeneratedTransformProcess &process)
{
  auto &list= process.parse_result.Cast<duckdb::ListParseResult>();
  duckdb::vector<duckdb::unique_ptr<duckdb::ParsedExpression>> values;
  for (duckdb::idx_t i= 1; i < process.child_results.size(); i++)
    values.push_back(
        process.TakeResult<duckdb::unique_ptr<duckdb::ParsedExpression>>(i));
  auto &order= list.Child<duckdb::OptionalParseResult>(4);
  duckdb::vector<duckdb::OrderByNode> keys;
  if (order.HasResult())
    keys= process.TakeResult<duckdb::vector<duckdb::OrderByNode>>(0);
  for (auto &key : keys)
  {
    /* A number is the position of an expression */
    if (key.expression->GetExpressionType() !=
        duckdb::ExpressionType::VALUE_CONSTANT)
      continue;
    const std::string number= key.expression->ToString();
    if (number.find_first_not_of("0123456789") != std::string::npos)
      continue;
    const unsigned long position= std::strtoul(number.c_str(), nullptr, 10);
    if (position < 1 || position > values.size())
      throw duckdb::ParserException("Unknown ORDER BY in GROUP_CONCAT");
    key.expression= values[position - 1]->Copy();
  }
  if (values.size() > 1)
  {
    auto joined= duckdb::make_uniq<duckdb::FunctionExpression>(
        "concat", std::move(values));
    values.clear();
    values.push_back(std::move(joined));
  }
  const bool distinct= list.Child<duckdb::OptionalParseResult>(2).HasResult();
  duckdb::unique_ptr<duckdb::ParsedExpression> key;
  if (distinct)
  {
    /* MariaDB drops the later ones of equal rows, and sorts then */
    for (const auto &order_key : keys)
      if (!order_key.expression->Equals(*values[0]))
        throw duckdb::ParserException(
            "GROUP_CONCAT(DISTINCT a ORDER BY b) sorts by another value");
    key= values[0]->Copy();
  }
  auto &separator= list.Child<duckdb::OptionalParseResult>(5);
  values.push_back(duckdb::ConstantExpression::FromValue(duckdb::Value(
      separator.HasResult()
          ? separator.GetResult()
                .Cast<duckdb::ListParseResult>()
                .Child<duckdb::StringLiteralParseResult>(1)
                .result
          : std::string(","))));
  if (distinct)
    values.push_back(std::move(key));
  auto result= duckdb::make_uniq<duckdb::FunctionExpression>(
      distinct ? MARIADB_CONCAT_DISTINCT : "group_concat", std::move(values));
  result->OrderByMutable()->orders= std::move(keys);
  return transformer.MakeResult<duckdb::unique_ptr<duckdb::ParsedExpression>>(
      std::move(result));
}

duckdb::arena_ptr<duckdb::TransformProcess> start_group_concat(
    duckdb::PEGTransformer &transformer, duckdb::ParseResult &parse_result)
{
  static const duckdb::TransformFrameOps operations{
      "MariadbGroupConcatExpression", initialize_group_concat,
      finalize_group_concat, nullptr};
  return transformer.MakeProcess<duckdb::GeneratedTransformProcess>(
      transformer, duckdb::TransformInput(parse_result), operations);
}

duckdb::arena_ptr<duckdb::TransformProcess> start_invalid_convert(
    duckdb::PEGTransformer &transformer, duckdb::ParseResult &parse_result)
{
  return transformer.MakeProcess<duckdb::FinalizeTransformProcess>(
      transformer, parse_result,
      [](duckdb::PEGTransformer &, duckdb::ParseResult &invalid_result)
          -> duckdb::arena_ptr<duckdb::TransformResultValue> {
        throw duckdb::ParserException(invalid_result.GetLocation(),
                                      "CONVERT requires an expression and a type");
      });
}

duckdb::arena_ptr<duckdb::TransformProcess> start_invalid_regex(
    duckdb::PEGTransformer &transformer, duckdb::ParseResult &parse_result)
{
  return transformer.MakeProcess<duckdb::FinalizeTransformProcess>(
      transformer, parse_result,
      [](duckdb::PEGTransformer &, duckdb::ParseResult &invalid_result)
          -> duckdb::arena_ptr<duckdb::TransformResultValue> {
        throw duckdb::ParserException(invalid_result.GetLocation(),
                                      "REGEXP/RLIKE requires a pattern expression");
      });
}

duckdb::arena_ptr<duckdb::TransformResultValue> finalize_current_time(
    duckdb::PEGTransformer &transformer, duckdb::ParseResult &parse_result)
{
  auto &list= parse_result.Cast<duckdb::ListParseResult>();
  auto &keyword= list.Child<duckdb::ListParseResult>(0)
                    .Child<duckdb::ChoiceParseResult>(0)
                    .GetResult().Cast<duckdb::KeywordParseResult>();
  auto &precision= list.Child<duckdb::OptionalParseResult>(2);
  if (precision.HasResult())
  {
    auto &number= precision.GetResult().Cast<duckdb::NumberParseResult>();
    if (duckdb::Identifier(keyword.keyword) == "CURRENT_DATE")
      throw duckdb::ParserException(number.GetLocation(),
                                    "CURRENT_DATE does not accept a precision");
    uint32_t value= 0;
    bool valid= true;
    for (char digit : number.number)
    {
      if (digit < '0' || digit > '9')
      {
        valid= false;
        break;
      }
      value= value * 10 + static_cast<uint32_t>(digit - '0');
      if (value > 6)
      {
        valid= false;
        break;
      }
    }
    if (!valid)
      throw duckdb::ParserException(number.GetLocation(),
                                    "Fractional seconds precision must be an integer from 0 to 6");
  }
  /*
    MariaDB CURRENT_DATE()/CURRENT_TIME(n)/CURRENT_TIMESTAMP(n) are unambiguously
    functions. Emit the corresponding DuckDB SQL-value function directly — the
    same FunctionExpression DuckDB's binder builds for the bare keyword in
    Binder::GetSQLValueFunction() — rather than a ColumnRefExpression that a user
    column of the same name would shadow and expose without a grant check.
  */
  duckdb::Identifier keyword_id(keyword.keyword);
  const char *function_name;
  if (keyword_id == "CURRENT_DATE")
    function_name= "current_date";
  else if (keyword_id == "CURRENT_TIME")
    function_name= "get_current_time";
  else
    function_name= "get_current_timestamp";
  duckdb::vector<duckdb::unique_ptr<duckdb::ParsedExpression>> children;
  auto result= duckdb::make_uniq<duckdb::FunctionExpression>(
      function_name, std::move(children));
  return transformer.MakeResult<duckdb::unique_ptr<duckdb::ParsedExpression>>(
      std::move(result));
}

duckdb::arena_ptr<duckdb::TransformProcess> start_current_time(
    duckdb::PEGTransformer &transformer, duckdb::ParseResult &parse_result)
{
  return transformer.MakeProcess<duckdb::FinalizeTransformProcess>(
      transformer, parse_result, finalize_current_time);
}

}

static void cast_marker_func(duckdb::DataChunk &args, duckdb::ExpressionState &,
                             duckdb::Vector &result)
{
  result.Reference(args.data[0]);
}

static void resolve_cast_marker(duckdb::ResolveScalarFunctionTypesInput &input)
{
  auto &function= input.GetBoundFunction();
  function.GetArguments()[0]= input.GetArgumentType(0);
  function.SetReturnType(input.GetArgumentType(0));
}

static void register_cast_marker(duckdb::DatabaseInstance &db)
{
  duckdb::ScalarFunction marker({duckdb::LogicalType::ANY},
                                duckdb::LogicalType::ANY, cast_marker_func);
  marker.SetResolveTypesCallback(resolve_cast_marker);
  duckdb::ScalarFunctionSet functions(MARIADB_CAST_MARKER);
  functions.AddFunction(std::move(marker));
  duckdb::CreateScalarFunctionInfo info(std::move(functions));
  duckdb::Catalog::GetSystemCatalog(db).CreateFunction(
      duckdb::CatalogTransaction::GetSystemTransaction(db), info);
}

void register_mariadb_dialect_functions(duckdb::DatabaseInstance &db)
{
  register_cast_marker(db);
  duckdb::ScalarFunction function(
      duckdb::vector<duckdb::LogicalType>{duckdb::LogicalType::ANY, duckdb::LogicalType::ANY},
      duckdb::LogicalType::UBIGINT, nullptr);
  function.SetResolveTypesCallback(resolve_xor);
  duckdb::ScalarFunctionSet functions("__mariadb_bit_xor");
  functions.AddFunction(std::move(function));
  duckdb::CreateScalarFunctionInfo info(std::move(functions));
  auto &catalog= duckdb::Catalog::GetSystemCatalog(db);
  catalog.CreateFunction(duckdb::CatalogTransaction::GetSystemTransaction(db), info);
}

void add_mariadb_expression_grammar(duckdb::ParsedGrammar &grammar)
{
  const auto &exponent= *grammar.GetRule("ExponentiationExpression");
  grammar.SetTransformProcess("ExponentiationExpression", start_xor,
                              exponent.collapsible, exponent.suppress_suggestions);
  const auto &bitwise= *grammar.GetRule("BitwiseExpression");
  grammar.SetTransformProcess("BitwiseExpression", start_bitwise,
                              bitwise.collapsible,
                              bitwise.suppress_suggestions);
  grammar.AddRule("MariadbUserVariable <- '@'", start_user_variable);
  grammar.AddTerminalRuleOverride(
      "MariadbUserVariable", [](const duckdb::PEGKeywordHelper &) {
        return duckdb::make_uniq<MariadbUserVariableMatcher>();
      });
  grammar.PrependChoice("SingleExpression", "MariadbUserVariable");
  grammar.AddRule(
      "MariadbInvalidConvertExpression <- 'CONVERT' FunctionExpressionArguments",
      start_invalid_convert);
  grammar.PrependChoice("SingleExpression", "MariadbInvalidConvertExpression");
  grammar.AddRule(
      "MariadbConvertExpression <- 'CONVERT' '(' Expression ',' Type ')'",
      start_convert);
  grammar.SetExpressionDepth("MariadbConvertExpression",
                             duckdb::ExpressionDepthKind::NESTING);
  grammar.PrependChoice("SingleExpression", "MariadbConvertExpression");
  grammar.AddRule(
      "MariadbCastExpression <- 'CAST' '(' Expression 'AS' Type ')'",
      start_convert);
  grammar.SetExpressionDepth("MariadbCastExpression",
                             duckdb::ExpressionDepthKind::NESTING);
  grammar.PrependChoice("SingleExpression", "MariadbCastExpression");
  grammar.AddRule(
      "MariadbExtractWeekExpression <- 'EXTRACT' '(' 'WEEK' 'FROM' Expression ')'",
      start_extract<true>);
  grammar.SetExpressionDepth("MariadbExtractWeekExpression",
                             duckdb::ExpressionDepthKind::NESTING);
  grammar.PrependChoice("SingleExpression", "MariadbExtractWeekExpression");
  grammar.AddRule(
      "MariadbExtractMicrosecondExpression <- "
      "'EXTRACT' '(' 'MICROSECOND' 'FROM' Expression ')'",
      start_extract<false>);
  grammar.SetExpressionDepth("MariadbExtractMicrosecondExpression",
                             duckdb::ExpressionDepthKind::NESTING);
  grammar.PrependChoice("SingleExpression",
                        "MariadbExtractMicrosecondExpression");
  grammar.AddRule("MariadbIntervalExpression <- 'INTERVAL' Expression Interval",
                  start_interval);
  grammar.SetExpressionDepth("MariadbIntervalExpression",
                             duckdb::ExpressionDepthKind::NESTING);
  grammar.PrependChoice("SingleExpression", "MariadbIntervalExpression");
  grammar.AddRule("MariadbSeparator <- 'SEPARATOR' StringLiteral");
  grammar.AddRule(
      "MariadbGroupConcatExpression <- 'GROUP_CONCAT' '(' DistinctKeyword? "
      "List(Expression) OrderByClause? MariadbSeparator? ')'",
      start_group_concat);
  grammar.SetExpressionDepth("MariadbGroupConcatExpression",
                             duckdb::ExpressionDepthKind::NESTING);
  grammar.PrependChoice("SingleExpression", "MariadbGroupConcatExpression");
  grammar.AddChoice("RegexMatchToken", "'REGEXP'");
  grammar.AddChoice("RegexMatchToken", "'RLIKE'");
  grammar.AddRule("MariadbInvalidRegexExpression <- 'REGEXP' / 'RLIKE'",
                  start_invalid_regex);
  grammar.AddChoice("BetweenLikeOpExpression", "MariadbInvalidRegexExpression");
  grammar.AddRule(
      "MariadbCurrentTimeExpression <- ('CURRENT_DATE' / 'CURRENT_TIME' / 'CURRENT_TIMESTAMP') "
      "'(' NumberLiteral? ')'",
      start_current_time);
  grammar.PrependChoice("SingleExpression", "MariadbCurrentTimeExpression");
}

}
