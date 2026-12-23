#include "duckdb_mariadb_json.h"
#include "duckdb/common/string_util.hpp"
#include "duckdb/parser/expression/comparison_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/lambda_expression.hpp"
#include "duckdb/parser/expression/operator_expression.hpp"
    for (auto *select : m_selects)
      replace_functions(*select);
  static ParsedPtr call(const char *name, ParsedPtr first, ParsedPtr second)
  {
    duckdb::vector<ParsedPtr> arguments;
    arguments.push_back(std::move(first));
    if (second)
      arguments.push_back(std::move(second));
    return duckdb::make_uniq<duckdb::FunctionExpression>(Identifier(name),
                                                         std::move(arguments));
  }

  static bool is_named(const ParsedExpression &expression, const char *name)
  {
    return expression.GetExpressionClass() == ExpressionClass::FUNCTION &&
           expression.Cast<duckdb::FunctionExpression>().FunctionName() ==
               Identifier(name);
  }

  void replace_arrow(ParsedPtr &expression)
  {
    ParsedPtr *document, *path;
    const bool unquotes= is_named(*expression, "->>");
    if (expression->GetExpressionClass() == ExpressionClass::LAMBDA)
    {
      auto &arrow= expression->Cast<duckdb::LambdaExpression>();
      if (arrow.Right().GetExpressionClass() == ExpressionClass::COMPARISON)
      {
        const auto name= expression->GetName();
        auto comparison= std::move(arrow.RightMutable());
        auto &operand=
            comparison->Cast<duckdb::ComparisonExpression>().LeftMutable();
        arrow.RightMutable()= std::move(operand);
        operand= std::move(expression);
        replace_arrow(operand);
        expression= std::move(comparison);
        expression->SetAlias(name);
        return;
      }
      document= &arrow.LeftMutable();
      path= &arrow.RightMutable();
    }
    else if (unquotes || is_named(*expression, "->"))
    {
      auto &arguments=
          expression->Cast<duckdb::FunctionExpression>().GetArgumentsMutable();
      document= &arguments[0].GetExpressionMutable();
      path= &arguments[1].GetExpressionMutable();
    }
    else
      return;
    if ((*document)->GetExpressionClass() != ExpressionClass::COLUMN_REF ||
        (*path)->GetExpressionClass() != ExpressionClass::CONSTANT)
    {
      m_refusal= "-> or ->> next to other operators";
      return;
    }
    const auto name= expression->GetName();
    auto value= call("json_extract", std::move(*document), std::move(*path));
    if (unquotes)
      value= call("json_unquote", std::move(value), nullptr);
    value->SetAlias(name);
    expression= std::move(value);
  }

  static void name_json_function(ParsedExpression &expression)
  {
    if (is_named(expression, "json_valid"))
      expression.Cast<duckdb::FunctionExpression>().SetFunctionName(
          MARIADB_JSON_VALID);
    else if (is_named(expression, "json_type"))
      expression.Cast<duckdb::FunctionExpression>().SetFunctionName(
          MARIADB_JSON_TYPE);
  }

  ParsedPtr session_value(const ParsedExpression &expression) const
  {
    std::string name;
    if (expression.GetExpressionClass() == ExpressionClass::COLUMN_REF)
    {
      const auto &column= expression.Cast<duckdb::ColumnRefExpression>();
      if (column.IsQualified())
        return nullptr;
      name= column.GetColumnName().GetIdentifierName();
      name= duckdb::StringUtil::Lower(name);
      if (name != "current_user" && name != "current_role")
        return nullptr;
    }
    else if (expression.GetExpressionClass() == ExpressionClass::FUNCTION &&
             expression.Cast<duckdb::FunctionExpression>()
                 .GetArguments()
                 .empty())
      name= duckdb::StringUtil::Lower(
          expression.Cast<duckdb::FunctionExpression>()
              .FunctionName()
              .GetIdentifierName());
    const auto found= m_names.session_values.find(name);
    if (found == m_names.session_values.end())
      return nullptr;
    auto value= duckdb::make_uniq<duckdb::OperatorExpression>(
        duckdb::ExpressionType::OPERATOR_COALESCE,
        duckdb::ConstantExpression::FromValue(
            found->second ? duckdb::Value(*found->second) : duckdb::Value()));
    value->SetAlias(expression.GetName());
    return value;
  }

  void replace_functions(SelectNode &select)
  {
    std::function<void(ParsedPtr &)> set= [&](ParsedPtr &expression) {
      replace_arrow(expression);
      name_json_function(*expression);
      if (auto value= session_value(*expression))
        expression= std::move(value);
      else
        ParsedExpressionIterator::EnumerateChildren(*expression, set);
    };
    visit_expressions(select, set);
    if (select.from_table)
      visit_tables(*select.from_table, set, [](duckdb::SubqueryRef &) {});
  }

