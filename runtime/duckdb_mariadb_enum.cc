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

#include "duckdb_mariadb_enum.h"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/vector_operations/unary_executor.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/function/function_binder.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/optimizer/optimizer_extension.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_case_expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/expression/bound_window_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/operator/logical_cte.hpp"
#include "duckdb/planner/operator/logical_cteref.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_window.hpp"

#include <unordered_map>

namespace myduck
{

using duckdb::Expression;
using duckdb::LogicalOperator;
using duckdb::LogicalType;
using ExprPtr= duckdb::unique_ptr<Expression>;

static const char *const ENUM_NUMBER= "mariadb_enum_number";

/* ----------------------------------------------------------------
   The number of a label
   ---------------------------------------------------------------- */

struct LabelsBindData : public duckdb::FunctionData
{
  std::unordered_map<std::string, uint64_t> numbers;
  std::string text;
  bool is_set= false;

  duckdb::unique_ptr<duckdb::FunctionData> Copy() const override
  {
    return duckdb::make_uniq<LabelsBindData>(*this);
  }
  bool Equals(const duckdb::FunctionData &other) const override
  {
    const auto &data= other.Cast<LabelsBindData>();
    return is_set == data.is_set && text == data.text;
  }

  uint64_t number(const std::string &label) const
  {
    const auto entry= numbers.find(label);
    return entry == numbers.end() ? 0 : entry->second;
  }
};

static duckdb::unique_ptr<duckdb::FunctionData>
bind_labels(duckdb::BindScalarFunctionInput &input)
{
  auto data= duckdb::make_uniq<LabelsBindData>();
  const auto labels= input.GetNonNullConstant(1);
  data->is_set= input.GetNonNullConstant(2).GetValue<bool>();
  data->text= labels.ToString();
  uint64_t number= 1;
  for (const auto &label : duckdb::ListValue::GetChildren(labels))
  {
    data->numbers.emplace(duckdb::StringValue::Get(label), number);
    number= data->is_set ? number << 1 : number + 1;
  }
  return data;
}

static void enum_number_func(duckdb::DataChunk &args,
                             duckdb::ExpressionState &state,
                             duckdb::Vector &result)
{
  const auto &data= state.expr.Cast<duckdb::BoundFunctionExpression>()
                        .BindInfo()
                        ->Cast<LabelsBindData>();
  duckdb::UnaryExecutor::Execute<duckdb::string_t, uint64_t>(
      args.data[0], result, args.size(), [&](duckdb::string_t value) {
        const std::string text= value.GetString();
        if (!data.is_set)
          return data.number(text);
        uint64_t bits= 0;
        for (size_t begin= 0; begin <= text.size();)
        {
          const size_t end= std::min(text.find(',', begin), text.size());
          bits|= data.number(text.substr(begin, end - begin));
          begin= end + 1;
        }
        return bits;
      });
}

/* ----------------------------------------------------------------
   Sort keys
   ---------------------------------------------------------------- */

/* The argument of a function that DuckDB adds for a collation, or nullptr */
static const Expression *argument_of_collation(const Expression &value)
{
  if (value.GetExpressionClass() != duckdb::ExpressionClass::BOUND_FUNCTION)
    return nullptr;
  const auto &function= value.Cast<duckdb::BoundFunctionExpression>();
  const auto &name= function.Function().GetName();
  return function.GetChildren().size() == 1 &&
                 (name == duckdb::Identifier("lower") ||
                  name == duckdb::Identifier("strip_accents"))
             ? function.GetChildren()[0].get()
             : nullptr;
}

const Expression &without_collation(const Expression &key)
{
  const Expression *value= &key;
  size_t functions= 0;
  for (; const Expression *argument= argument_of_collation(*value); functions++)
    value= argument;
  const auto &type= value->GetReturnType();
  if (type.id() != duckdb::LogicalTypeId::VARCHAR)
    return key;
  const std::string collation= duckdb::StringType::GetCollation(type);
  const size_t parts=
      collation.empty()
          ? 0
          : duckdb::StringUtil::Split(collation, ".").size();
  return functions == parts ? *value : key;
}

static bool is_cast(const Expression &expression)
{
  return expression.GetExpressionClass() ==
             duckdb::ExpressionClass::BOUND_FUNCTION &&
         duckdb::BoundCastExpression::IsCast(expression);
}

const Expression *number_as_text(const Expression &operand)
{
  const Expression *value= &operand;
  while (const Expression *argument= argument_of_collation(*value))
    value= argument;
  if (!is_cast(*value))
    return nullptr;
  const auto &cast= value->Cast<duckdb::BoundFunctionExpression>();
  return duckdb::BoundCastExpression::SourceType(cast).IsNumeric() &&
                 duckdb::BoundCastExpression::TargetType(cast).id() ==
                     duckdb::LogicalTypeId::VARCHAR
             ? &duckdb::BoundCastExpression::Child(cast)
             : nullptr;
}

class EnumSorter : public duckdb::LogicalOperatorVisitor
{
public:
  EnumSorter(duckdb::ClientContext &context, const EnumColumns &columns)
      : m_context(context), m_columns(columns)
  {
    for (const auto &column : columns)
      m_has_others|= column.table.empty();
  }

  EnumUse use;

  const EnumColumn *column_of(const Expression &value,
                              const LogicalOperator &op) const
  {
    return find_in_children(without_collation(value), op);
  }

  void find_ctes(LogicalOperator &op)
  {
    if (op.type == duckdb::LogicalOperatorType::LOGICAL_MATERIALIZED_CTE ||
        op.type == duckdb::LogicalOperatorType::LOGICAL_RECURSIVE_CTE)
      m_ctes.push_back(&op.Cast<duckdb::LogicalCTE>());
    for (auto &child : op.children)
      find_ctes(*child);
  }

  void VisitOperator(LogicalOperator &op) override
  {
    if (op.type == duckdb::LogicalOperatorType::LOGICAL_ORDER_BY)
      replace_keys(op.Cast<duckdb::LogicalOrder>().orders, op);
    duckdb::LogicalOperatorVisitor::EnumerateExpressions(
        op, [&](ExprPtr *expression) { visit_expression(**expression, op); });
    if (op.type == duckdb::LogicalOperatorType::LOGICAL_COMPARISON_JOIN ||
        op.type == duckdb::LogicalOperatorType::LOGICAL_DELIM_JOIN)
      for (const auto &condition :
           op.Cast<duckdb::LogicalComparisonJoin>().conditions)
        if (condition.IsComparison())
          find_number(condition.GetLHS(), condition.GetRHS(), op);
    for (auto &child : op.children)
      VisitOperator(*child);
  }

private:
  bool is_enum(const Expression &value, const LogicalOperator &op) const
  {
    return m_has_others ? !value.IsFoldable()
                        : find_in_children(without_collation(value), op) !=
                              nullptr;
  }

  /* number IN (SELECT enum), where DuckDB compares both as text */
  void find_number(const Expression &left, const Expression &right,
                   const LogicalOperator &op)
  {
    use.as_number|= (number_as_text(left) && is_enum(right, op)) ||
                    (number_as_text(right) && is_enum(left, op));
  }

  void visit_expression(Expression &expression, LogicalOperator &op)
  {
    if (is_cast(expression))
    {
      const auto &cast= expression.Cast<duckdb::BoundFunctionExpression>();
      const auto &type= duckdb::BoundCastExpression::TargetType(cast);
      use.as_number|=
          duckdb::BoundCastExpression::SourceType(cast).id() ==
              duckdb::LogicalTypeId::VARCHAR &&
          (type.IsNumeric() || type.id() == duckdb::LogicalTypeId::BOOLEAN) &&
          is_enum(duckdb::BoundCastExpression::Child(cast), op);
    }
    else if (duckdb::BoundComparisonExpression::IsComparison(expression))
    {
      const auto &comparison=
          expression.Cast<duckdb::BoundFunctionExpression>();
      find_number(duckdb::BoundComparisonExpression::Left(comparison),
                  duckdb::BoundComparisonExpression::Right(comparison), op);
    }
    if (expression.GetExpressionClass() ==
        duckdb::ExpressionClass::BOUND_WINDOW)
      replace_keys(
          expression.Cast<duckdb::BoundWindowExpression>().OrderByMutable(), op);
    else if (expression.GetExpressionClass() ==
             duckdb::ExpressionClass::BOUND_AGGREGATE)
    {
      auto &aggregate= expression.Cast<duckdb::BoundAggregateExpression>();
      if (aggregate.GetOrderBysMutable() && !aggregate.IsDistinct())
        replace_keys(aggregate.GetOrderBysMutable()->orders, op);
    }
    duckdb::ExpressionIterator::EnumerateChildren(
        expression, [&](Expression &child) { visit_expression(child, op); });
  }

  void replace_keys(duckdb::vector<duckdb::BoundOrderByNode> &keys,
                    LogicalOperator &op)
  {
    for (auto &key : keys)
    {
      const Expression &value= without_collation(*key.expression);
      const EnumColumn *column= nullptr;
      for (auto &child : op.children)
        if (!column)
          column= find_column(value, *child);
      if (!column)
        continue;
      duckdb::vector<duckdb::Value> labels;
      for (const auto &label : column->labels)
        labels.emplace_back(label);
      duckdb::vector<ExprPtr> arguments;
      arguments.push_back(value.Copy());
      arguments.push_back(duckdb::make_uniq<duckdb::BoundConstantExpression>(
          duckdb::Value::LIST(LogicalType::VARCHAR, std::move(labels))));
      arguments.push_back(duckdb::make_uniq<duckdb::BoundConstantExpression>(
          duckdb::Value::BOOLEAN(column->is_set)));
      duckdb::FunctionBinder binder(m_context);
      key.expression= binder.BindScalarFunction(
          duckdb::Identifier(DEFAULT_SCHEMA), duckdb::Identifier(ENUM_NUMBER),
          std::move(arguments));
      use.sort_keys++;
    }
  }

  /*
    DuckDB shows a group with a collation in a ROLLUP as
    CASE WHEN group IS NULL THEN NULL ELSE first(text) END
  */
  static const Expression &group_of_rollup(const Expression &value,
                                           const LogicalOperator &source)
  {
    if (value.GetExpressionClass() != duckdb::ExpressionClass::BOUND_CASE ||
        source.children.empty())
      return value;
    const LogicalOperator *groups= source.children[0].get();
    while (groups->type == duckdb::LogicalOperatorType::LOGICAL_FILTER)
      groups= groups->children[0].get();
    const auto &choice= value.Cast<duckdb::BoundCaseExpression>();
    if (groups->type !=
            duckdb::LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY ||
        choice.CaseChecks().size() != 1)
      return value;
    const auto &aggregate= groups->Cast<duckdb::LogicalAggregate>();
    if (aggregate.grouping_sets.size() < 2)
      return value;
    const auto is_column= [](const Expression &column,
                             duckdb::TableIndex table) {
      return column.GetExpressionClass() ==
                 duckdb::ExpressionClass::BOUND_COLUMN_REF &&
             column.Cast<duckdb::BoundColumnRefExpression>()
                     .Binding()
                     .table_index == table;
    };
    const auto is_first= [&](const Expression &column) {
      if (!is_column(column, aggregate.aggregate_index))
        return false;
      const auto &found=
          *aggregate.expressions[column.Cast<duckdb::BoundColumnRefExpression>()
                                     .Binding()
                                     .column_index.GetIndex()];
      return found.GetExpressionClass() ==
                 duckdb::ExpressionClass::BOUND_AGGREGATE &&
             found.Cast<duckdb::BoundAggregateExpression>()
                     .Function()
                     .GetName() == duckdb::Identifier("first");
    };
    const auto is_null= [](const Expression &constant) {
      return constant.GetExpressionClass() ==
                 duckdb::ExpressionClass::BOUND_CONSTANT &&
             constant.Cast<duckdb::BoundConstantExpression>()
                 .GetValue()
                 .IsNull();
    };
    const auto &check= choice.CaseChecks()[0];
    return check.when_expr->GetExpressionType() ==
                       duckdb::ExpressionType::OPERATOR_IS_NULL &&
                   is_column(*check.when_expr
                                  ->Cast<duckdb::BoundOperatorExpression>()
                                  .GetChildren()[0],
                             aggregate.group_index) &&
                   is_null(*check.then_expr) && is_first(choice.Else())
               ? choice.Else()
               : value;
  }

  const EnumColumn *find_column(const Expression &value,
                                const LogicalOperator &source) const
  {
    if (value.GetExpressionClass() == duckdb::ExpressionClass::BOUND_AGGREGATE)
    {
      const auto &aggregate= value.Cast<duckdb::BoundAggregateExpression>();
      const auto &name= aggregate.Function().GetName();
      /* MAX() of text with a collation is arg_max(text, key) */
      for (const char *same : {"first", "any_value", "arbitrary", "min", "max",
                               "arg_min", "arg_max"})
        if (name == duckdb::Identifier(same) &&
            !aggregate.GetChildren().empty())
          return find_in_children(
              without_collation(*aggregate.GetChildren()[0]), source);
      return nullptr;
    }
    /* MAX(column) OVER (...), LAG(column) */
    if (value.GetExpressionClass() == duckdb::ExpressionClass::BOUND_WINDOW)
    {
      const auto &window= value.Cast<duckdb::BoundWindowExpression>();
      return window.GetReturnType().id() == duckdb::LogicalTypeId::VARCHAR &&
                     !window.GetChildren().empty()
                 ? find_in_children(without_collation(*window.GetChildren()[0]),
                                    source)
                 : nullptr;
    }
    if (value.GetExpressionClass() != duckdb::ExpressionClass::BOUND_COLUMN_REF)
      return nullptr;
    const auto &binding=
        value.Cast<duckdb::BoundColumnRefExpression>().Binding();
    const auto position= binding.column_index.GetIndex();
    switch (source.type)
    {
    case duckdb::LogicalOperatorType::LOGICAL_PROJECTION: {
      const auto &projection= source.Cast<duckdb::LogicalProjection>();
      if (binding.table_index == projection.table_index)
        return position < projection.expressions.size()
                   ? find_in_children(group_of_rollup(
                                          *projection.expressions[position],
                                          projection),
                                      source)
                   : nullptr;
      break;
    }
    case duckdb::LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY: {
      const auto &aggregate= source.Cast<duckdb::LogicalAggregate>();
      if (binding.table_index == aggregate.group_index)
        return position < aggregate.groups.size()
                   ? find_in_children(*aggregate.groups[position], source)
                   : nullptr;
      if (binding.table_index == aggregate.aggregate_index)
        return position < aggregate.expressions.size()
                   ? find_column(*aggregate.expressions[position], source)
                   : nullptr;
      break;
    }
    case duckdb::LogicalOperatorType::LOGICAL_WINDOW: {
      const auto &window= source.Cast<duckdb::LogicalWindow>();
      if (binding.table_index == window.window_index)
        return position < window.expressions.size()
                   ? find_column(*window.expressions[position], source)
                   : nullptr;
      break;
    }
    case duckdb::LogicalOperatorType::LOGICAL_CTE_REF: {
      const auto &reference= source.Cast<duckdb::LogicalCTERef>();
      if (binding.table_index != reference.table_index)
        return nullptr;
      for (auto *cte : m_ctes)
        if (cte->table_index == reference.cte_index)
          return find_in_result(position, value.GetReturnType(),
                                *cte->children[0]);
      return nullptr;
    }
    case duckdb::LogicalOperatorType::LOGICAL_RECURSIVE_CTE:
      return binding.table_index ==
                     source.Cast<duckdb::LogicalCTE>().table_index
                 ? find_in_result(position, value.GetReturnType(),
                                  *source.children[0])
                 : nullptr;
    case duckdb::LogicalOperatorType::LOGICAL_GET:
      return find_in_table(binding, source.Cast<duckdb::LogicalGet>());
    default:
      break;
    }
    return find_in_children(value, source);
  }

  const EnumColumn *find_in_children(const Expression &value,
                                     const LogicalOperator &source) const
  {
    for (const auto &child : source.children)
      if (const EnumColumn *column= find_column(value, *child))
        return column;
    return nullptr;
  }

  const EnumColumn *find_in_result(size_t position, const LogicalType &type,
                                   LogicalOperator &source) const
  {
    const auto bindings= source.GetColumnBindings();
    if (position >= bindings.size())
      return nullptr;
    const duckdb::BoundColumnRefExpression column(type, bindings[position]);
    return find_column(column, source);
  }

  const EnumColumn *find_in_table(const duckdb::ColumnBinding &binding,
                                  const duckdb::LogicalGet &get) const
  {
    const auto table= get.GetTable();
    const auto &ids= get.GetColumnIds();
    const auto position= binding.column_index.GetIndex();
    if (binding.table_index != get.table_index || !table ||
        position >= ids.size() || ids[position].IsVirtualColumn())
      return nullptr;
    const auto &name=
        table->GetColumn(duckdb::LogicalIndex(ids[position].GetPrimaryIndex()))
            .Name();
    for (const auto &column : m_columns)
      if (table->schema.name == duckdb::Identifier(column.schema) &&
          table->name == duckdb::Identifier(column.table) &&
          name == duckdb::Identifier(column.column))
        return &column;
    return nullptr;
  }

  duckdb::ClientContext &m_context;
  const EnumColumns &m_columns;
  bool m_has_others= false;
  std::vector<const duckdb::LogicalCTE *> m_ctes;
};

EnumUse sort_enums_by_number(duckdb::ClientContext &context,
                            LogicalOperator &plan, const EnumColumns &columns)
{
  EnumSorter sorter(context, columns);
  sorter.find_ctes(plan);
  sorter.VisitOperator(plan);
  return sorter.use;
}

/* ----------------------------------------------------------------
   Registration
   ---------------------------------------------------------------- */

static thread_local const EnumColumns *sorted_enums= nullptr;

SortedEnums::SortedEnums(const EnumColumns &columns)
{
  sorted_enums= columns.empty() ? nullptr : &columns;
}

SortedEnums::~SortedEnums() { sorted_enums= nullptr; }

const std::vector<std::string> *
labels_of_both(duckdb::ClientContext &context, const Expression &left,
               const Expression &right, const LogicalOperator &op)
{
  if (!sorted_enums)
    return nullptr;
  const EnumSorter columns(context, *sorted_enums);
  const EnumColumn *a= columns.column_of(left, op),
                   *b= columns.column_of(right, op);
  return a && b && !a->is_set && !b->is_set && a->labels == b->labels
             ? &a->labels
             : nullptr;
}

void sort_used_enums(duckdb::ClientContext &context, LogicalOperator &plan)
{
  if (sorted_enums)
    sort_enums_by_number(context, plan, *sorted_enums);
}

void register_mariadb_enum_functions(duckdb::DatabaseInstance &db)
{
  duckdb::ScalarFunction function(
      ENUM_NUMBER,
      {LogicalType::VARCHAR, LogicalType::LIST(LogicalType::VARCHAR),
       LogicalType::BOOLEAN},
      LogicalType::UBIGINT, enum_number_func, bind_labels);
  duckdb::CreateScalarFunctionInfo info(std::move(function));
  info.on_conflict= duckdb::OnCreateConflict::REPLACE_ON_CONFLICT;
  duckdb::Catalog::GetSystemCatalog(db).CreateFunction(
      duckdb::CatalogTransaction::GetSystemTransaction(db), info);
}

} // namespace myduck
