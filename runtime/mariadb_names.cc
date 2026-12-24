#include "duckdb/common/string_util.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/operator_expression.hpp"
    for (auto *select : m_selects)
      set_session_values(*select);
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

  void set_session_values(SelectNode &select) const
  {
    std::function<void(ParsedPtr &)> set= [&](ParsedPtr &expression) {
      if (auto value= session_value(*expression))
        expression= std::move(value);
      else
        ParsedExpressionIterator::EnumerateChildren(*expression, set);
    };
    visit_expressions(select, set);
    if (select.from_table)
      visit_tables(*select.from_table, set, [](duckdb::SubqueryRef &) {});
  }

