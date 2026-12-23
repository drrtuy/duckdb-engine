#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/comparison_expression.hpp"
#include "duckdb/parser/expression/star_expression.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include <atomic>
const char *const NEXT_STEP= "mariadb_next_step";
const char *const STEP_COLUMN= "mariadb recursion step";
class RecursionLimit
{
public:
  explicit RecursionLimit(uint64_t steps) : m_steps(steps) {}

  const std::string &refusal() const { return m_refusal; }

  void add(QueryNode &root)
  {
    std::vector<duckdb::CommonTableExpressionInfo *> found;
    auto visit= [&](QueryNode &node) {
      for (auto &cte : node.cte_map.map)
        if (cte.second->query_node &&
            cte.second->query_node->type == QueryNodeType::RECURSIVE_CTE_NODE)
          found.push_back(cte.second.get());
    };
    visit_nodes(root, visit);
    for (auto *cte : found)
      limit(*cte);
  }

private:
  static bool names(const duckdb::TableRef &table, const Identifier &name)
  {
    if (table.type != duckdb::TableReferenceType::BASE_TABLE)
      return false;
    const auto &qualified=
        table.Cast<duckdb::BaseTableRef>().GetQualifiedName();
    return qualified.Schema().empty() && qualified.Name() == name;
  }

  static size_t count_names(duckdb::TableRef &table, const Identifier &name)
  {
    if (table.type == duckdb::TableReferenceType::JOIN)
    {
      auto &join= table.Cast<duckdb::JoinRef>();
      return count_names(*join.left, name) + count_names(*join.right, name);
    }
    return names(table, name);
  }

  static size_t count_names(QueryNode &root, const Identifier &name)
  {
    size_t count= 0;
    auto visit= [&](QueryNode &node) {
      if (node.type == QueryNodeType::SELECT_NODE &&
          node.Cast<SelectNode>().from_table)
        count+= count_names(*node.Cast<SelectNode>().from_table, name);
    };
    visit_nodes(root, visit);
    return count;
  }

  static duckdb::TableRef *find_kept(duckdb::TableRef &table,
                                     const Identifier &name)
  {
    if (names(table, name))
      return &table;
    if (table.type != duckdb::TableReferenceType::JOIN)
      return nullptr;
    auto &join= table.Cast<duckdb::JoinRef>();
    if (join.type != duckdb::JoinType::RIGHT)
      if (auto *found= find_kept(*join.left, name))
        return found;
    if (join.type != duckdb::JoinType::LEFT)
      return find_kept(*join.right, name);
    return nullptr;
  }

  static ParsedPtr number(int64_t value)
  {
    return duckdb::ConstantExpression::FromValue(duckdb::Value::BIGINT(value));
  }

  static bool start_steps(QueryNode &node)
  {
    if (node.type == QueryNodeType::SET_OPERATION_NODE)
    {
      auto &children= node.Cast<duckdb::SetOperationNode>().children;
      return node.Cast<duckdb::SetOperationNode>().setop_all &&
             std::all_of(children.begin(), children.end(),
                         [](const auto &child) { return start_steps(*child); });
    }
    if (node.type != QueryNodeType::SELECT_NODE)
      return false;
    auto step= number(0);
    step->SetAlias(Identifier(STEP_COLUMN));
    node.Cast<SelectNode>().select_list.push_back(std::move(step));
    return node.modifiers.empty();
  }

  static bool sums_up(const SelectNode &select)
  {
    return !select.groups.group_expressions.empty() || select.having ||
           !select.modifiers.empty();
  }

  void limit(duckdb::CommonTableExpressionInfo &cte)
  {
    auto &node= cte.query_node->Cast<duckdb::RecursiveCTENode>();
    const Identifier name= node.ctename;
    const size_t uses= count_names(*node.right, name);
    if (!uses && !count_names(*node.left, name))
      return;
    m_refusal= "a recursive CTE whose steps DuckDB cannot count";
    if (uses != 1 || count_names(*node.left, name) || !node.union_all ||
        !m_steps || node.right->type != QueryNodeType::SELECT_NODE)
      return;
    auto &select= node.right->Cast<SelectNode>();
    auto *table=
        select.from_table ? find_kept(*select.from_table, name) : nullptr;
    if (!table || sums_up(select) || !start_steps(*node.left))
      return;

    const Identifier alias= table->alias.empty() ? name : table->alias;
    auto step= [&]() {
      return duckdb::make_uniq<duckdb::ColumnRefExpression>(
          Identifier(STEP_COLUMN), alias);
    };
    duckdb::vector<ParsedPtr> arguments;
    arguments.push_back(step());
    arguments.push_back(number((int64_t) m_steps));
    select.select_list.push_back(duckdb::make_uniq<FunctionExpression>(
        Identifier(NEXT_STEP), std::move(arguments)));
    ParsedPtr is_allowed= duckdb::make_uniq<duckdb::ComparisonExpression>(
        duckdb::ExpressionType::COMPARE_LESSTHAN, step(),
        number((int64_t) m_steps));
    if (select.where_clause)
      select.where_clause= duckdb::make_uniq<duckdb::ConjunctionExpression>(
          duckdb::ExpressionType::CONJUNCTION_AND, std::move(is_allowed),
          std::move(select.where_clause));
    else
      select.where_clause= std::move(is_allowed);
    hide_steps(cte, name);
    m_refusal.clear();
  }

  static void hide_steps(duckdb::CommonTableExpressionInfo &cte,
                         const Identifier &name)
  {
    auto inner= duckdb::make_uniq<duckdb::CommonTableExpressionInfo>();
    auto &node= cte.query_node->Cast<duckdb::RecursiveCTENode>();
    if (!node.aliases.empty())
      node.aliases.push_back(Identifier(STEP_COLUMN));
    inner->aliases= node.aliases;
    inner->query_node= std::move(cte.query_node);
    auto outer= duckdb::make_uniq<SelectNode>();
    outer->cte_map.map.insert(name, std::move(inner));
    auto star= duckdb::make_uniq<duckdb::StarExpression>();
    star->ExcludeListMutable().insert(
        duckdb::QualifiedColumnName(Identifier(STEP_COLUMN)));
    outer->select_list.push_back(std::move(star));
    auto table= duckdb::make_uniq<duckdb::BaseTableRef>();
    table->SetTable(name);
    outer->from_table= std::move(table);
    cte.query_node= std::move(outer);
  }

  const uint64_t m_steps;
  std::string m_refusal;
};

struct RecursionState : public duckdb::ClientContextState
{
  std::atomic<bool> limit_reached{false};
};

const char *const RECURSION_STATE= "mariadb_recursion";

void next_step(duckdb::DataChunk &args, duckdb::ExpressionState &state,
               duckdb::Vector &result)
{
  bool reached= false;
  duckdb::BinaryExecutor::Execute<int64_t, int64_t, int64_t>(
      args.data[0], args.data[1], result, args.size(),
      [&](int64_t step, int64_t last) {
        reached|= step + 1 >= last;
        return step + 1;
      });
  if (reached)
    state.GetContext()
        .registered_state->GetOrCreate<RecursionState>(RECURSION_STATE)
        ->limit_reached= true;
}

  if (!strict.refusal().empty())
    return strict.refusal();
  RecursionLimit recursion(checks.recursive_steps);
  recursion.add(*statement.node);
  return recursion.refusal();
}

bool take_recursion_limit_reached(duckdb::ClientContext &context)
{
  auto state= context.registered_state->Get<RecursionState>(RECURSION_STATE);
  return state && state->limit_reached.exchange(false);
  duckdb::ScalarFunctionSet steps{Identifier(NEXT_STEP)};
  steps.AddFunction(
      duckdb::ScalarFunction({LogicalType::BIGINT, LogicalType::BIGINT},
                             LogicalType::BIGINT, next_step));
  duckdb::CreateScalarFunctionInfo info(std::move(steps));
  info.on_conflict= duckdb::OnCreateConflict::REPLACE_ON_CONFLICT;
  catalog.CreateFunction(transaction, info);
