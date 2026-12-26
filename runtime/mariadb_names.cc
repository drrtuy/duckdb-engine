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

#include "mariadb_names.h"
#include "mariadb_query_nodes.h"
#include "duckdb_mariadb_json.h"

#include "duckdb/common/string_util.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/comparison_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/lambda_expression.hpp"
#include "duckdb/parser/expression/operator_expression.hpp"
#include "duckdb/parser/expression/star_expression.hpp"
#include "duckdb/parser/expression/window_expression.hpp"

#include <algorithm>
#include <functional>

namespace myduck
{

namespace
{

class NameResolver
{
public:
  explicit NameResolver(const StatementNames &names) : m_names(names) {}

  const std::string &refusal() const { return m_refusal; }

  void resolve(QueryNode &node)
  {
    collect(node);
    for (auto *select : m_selects)
      replace_functions(*select);
    if (m_windows)
      for (auto *select : m_selects)
        name_window_keys(*select);
    if (!m_merged_joins || !m_stars)
      return;
    std::vector<SelectNode *> results;
    collect_results(node, results);
    if (results.size() == m_names.selects.size())
      for (size_t i= 0; i < results.size(); i++)
        expand_star(*results[i], m_names.selects[i]);
    check(node, true);
  }

private:
  static bool is_star(const ParsedPtr &expression)
  {
    return expression->GetExpressionClass() == ExpressionClass::STAR;
  }

  static bool has_star(const SelectNode &select)
  {
    return std::any_of(select.select_list.begin(), select.select_list.end(),
                       is_star);
  }

  static bool merges_columns(const duckdb::JoinRef &join)
  {
    return !join.using_columns.empty() ||
           join.ref_type == duckdb::JoinRefType::NATURAL;
  }

  static bool merges_columns(const duckdb::TableRef &table)
  {
    if (table.type != duckdb::TableReferenceType::JOIN)
      return false;
    const auto &join= table.Cast<duckdb::JoinRef>();
    return merges_columns(join) || merges_columns(*join.left) ||
           merges_columns(*join.right);
  }

  void collect(QueryNode &root)
  {
    auto find_windows= [&](const ParsedPtr &expression) {
      m_windows|= has_window(*expression);
    };
    auto visit= [&](QueryNode &node) {
      if (node.type != QueryNodeType::SELECT_NODE)
        return;
      auto &select= node.Cast<SelectNode>();
      m_selects.push_back(&select);
      m_stars+= std::count_if(select.select_list.begin(),
                              select.select_list.end(), is_star);
      m_merged_joins|= select.from_table && merges_columns(*select.from_table);
      visit_expressions(select, find_windows);
    };
    visit_nodes(root, visit);
  }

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

  static bool has_window(const ParsedExpression &expression)
  {
    bool found= expression.GetExpressionClass() == ExpressionClass::WINDOW;
    ParsedExpressionIterator::EnumerateChildren(
        expression, [&](const ParsedExpression &child) {
          found= found || has_window(child);
        });
    return found;
  }

  static const ParsedExpression *selected_as(const SelectNode &select,
                                             const Identifier &name)
  {
    const ParsedExpression *column= nullptr;
    for (const auto &expression : select.select_list)
    {
      if (expression->HasAlias() && expression->GetAlias() == name)
        return expression.get();
      if (!expression->HasAlias() &&
          expression->GetExpressionClass() == ExpressionClass::COLUMN_REF &&
          expression->Cast<duckdb::ColumnRefExpression>().GetColumnName() ==
              name)
        column= expression.get();
    }
    return column;
  }

  static void name_window_keys(SelectNode &select)
  {
    std::vector<std::pair<ParsedPtr *, ParsedPtr>> keys;
    std::function<void(ParsedPtr &)> find= [&](ParsedPtr &expression) {
      if (expression->GetExpressionClass() == ExpressionClass::WINDOW)
        for (auto &order :
             expression->Cast<duckdb::WindowExpression>().OrderByMutable())
        {
          auto &key= order.expression;
          if (key->GetExpressionClass() != ExpressionClass::COLUMN_REF ||
              key->Cast<duckdb::ColumnRefExpression>().IsQualified())
            continue;
          const auto *selected= selected_as(select, key->GetName());
          if (!selected || has_window(*selected))
            continue;
          keys.emplace_back(&key, selected->Copy());
          keys.back().second->ClearAlias();
        }
      ParsedExpressionIterator::EnumerateChildren(*expression, find);
    };
    for (auto &expression : select.select_list)
      find(expression);
    ParsedExpressionIterator::EnumerateQueryNodeModifiers(select, find);
    for (auto &key : keys)
      *key.first= std::move(key.second);
  }

  static void collect_results(QueryNode &node, std::vector<SelectNode *> &results)
  {
    if (node.type == QueryNodeType::SELECT_NODE)
      results.push_back(&node.Cast<SelectNode>());
    if (node.type == QueryNodeType::SET_OPERATION_NODE)
      for (auto &child : node.Cast<duckdb::SetOperationNode>().children)
        collect_results(*child, results);
  }

  void expand_star(
      SelectNode &select,
      const std::vector<std::pair<std::string, std::string>> &names)
  {
    auto &list= select.select_list;
    const size_t others= list.size() - 1, columns= names.size();
    if (std::count_if(list.begin(), list.end(), is_star) != 1 ||
        columns <= others)
      return;
    const size_t place=
        std::find_if(list.begin(), list.end(), is_star) - list.begin();
    duckdb::vector<ParsedPtr> expanded;
    for (size_t i= place; i < place + columns - others; i++)
    {
      const auto &column= names[i];
      if (column.second.empty())
        return;
      expanded.push_back(duckdb::make_uniq<duckdb::ColumnRefExpression>(
          Identifier(column.second), Identifier(column.first)));
    }
    list.erase(list.begin() + place);
    list.insert(list.begin() + place,
                std::make_move_iterator(expanded.begin()),
                std::make_move_iterator(expanded.end()));
    m_stars--;
  }

  void check(QueryNode &node, bool has_order)
  {
    for (auto &cte : node.cte_map.map)
      if (cte.second->query_node)
        check(*cte.second->query_node,
              !cte.second->aliases.empty() || m_stars > 1);
    if (node.type == QueryNodeType::SET_OPERATION_NODE)
      for (auto &child : node.Cast<duckdb::SetOperationNode>().children)
        check(*child, true);
    if (node.type == QueryNodeType::RECURSIVE_CTE_NODE)
    {
      auto &recursive= node.Cast<duckdb::RecursiveCTENode>();
      check(*recursive.left, true);
      check(*recursive.right, true);
    }
    if (node.type != QueryNodeType::SELECT_NODE)
      return;
    auto &select= node.Cast<SelectNode>();
    const bool shows_star= has_star(select);
    if (has_order && select.from_table &&
        std::any_of(select.select_list.begin(), select.select_list.end(),
                    [](const ParsedPtr &expression) {
                      return is_star(expression) &&
                             expression->Cast<duckdb::StarExpression>()
                                 .RelationName()
                                 .empty();
                    }) &&
        merges_columns(*select.from_table))
      m_refusal= "* of a join with USING, whose columns DuckDB sorts "
                 "in another way";
    auto check_subquery= [&](duckdb::SubqueryExpression &subquery) {
      check(*subquery.SubqueryMutable()->node,
            subquery.GetSubqueryType() != duckdb::SubqueryType::EXISTS &&
                subquery.GetSubqueryType() !=
                    duckdb::SubqueryType::NOT_EXISTS);
    };
    auto check_expression= [&](ParsedPtr &expression) {
      visit_subqueries(*expression, check_subquery);
    };
    visit_expressions(select, check_expression);
    if (select.from_table)
      visit_tables(*select.from_table, check_expression,
                   [&](duckdb::SubqueryRef &derived) {
                     check(*derived.subquery->node,
                           shows_star || !derived.column_name_alias.empty());
                   });
  }

  const StatementNames &m_names;
  std::vector<SelectNode *> m_selects;
  size_t m_stars= 0;
  bool m_windows= false;
  bool m_merged_joins= false;
  std::string m_refusal;
};

} // namespace

std::string resolve_mariadb_names(duckdb::SelectStatement &statement,
                                  const StatementNames &names)
{
  NameResolver resolver(names);
  resolver.resolve(*statement.node);
  return resolver.refusal();
}

} // namespace myduck
