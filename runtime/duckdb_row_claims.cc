#include <my_global.h>

#undef UNKNOWN

#include "duckdb.hpp"
#include "duckdb_row_claims.h"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/duck_table_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/execution/operator/helper/physical_execute.hpp"
#include "duckdb/execution/operator/persistent/physical_delete.hpp"
#include "duckdb/execution/operator/persistent/physical_update.hpp"
#include "duckdb/execution/physical_operator.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/prepared_statement_data.hpp"
#include "duckdb/planner/extension_callback.hpp"

#include <algorithm>
#include <atomic>
#include <bitset>
#include <condition_variable>
#include <functional>
#include <map>
#include <mutex>
#include <set>

namespace myduck
{

static constexpr uint64_t ABORTED= ~0ULL;
static constexpr size_t MOST_ENDED_CLAIMS= 8;

struct RowOwner
{
  uint64_t begin= 0, end= 0;
  bool holds_keys= false;
};

template <size_t N> struct ClaimOf
{
  RowOwnerRef owner;
  std::bitset<N> rows;
};

using Claim= ClaimOf<STANDARD_VECTOR_SIZE>;
static constexpr uint64_t KEY_BLOCK= 64;
using KeyClaim= ClaimOf<KEY_BLOCK>;

template <size_t N>
using ClaimMap= std::map<std::pair<duckdb::idx_t, duckdb::idx_t>,
                         duckdb::vector<ClaimOf<N>>>;

static std::atomic<size_t> key_holders{0};
static std::mutex mutex;
static std::condition_variable owner_ended;
static uint64_t timeline= 1, finished= 0;
static std::multiset<uint64_t> active;
static ClaimMap<STANDARD_VECTOR_SIZE> claims;
static ClaimMap<KEY_BLOCK> key_claims;
struct TableHold
{
  RowOwnerRef owner, ended;
};

static std::map<duckdb::idx_t, TableHold> held_tables;

static bool forgotten(const RowOwnerRef &owner)
{
  const auto end= owner->end;
  return end == ABORTED ||
         (end && (active.empty() || end < *active.begin()));
}

template <size_t N> static bool forgotten_claim(const ClaimOf<N> &claim)
{ return forgotten(claim.owner); }

template <size_t N> static void drop_forgotten(duckdb::vector<ClaimOf<N>> &list)
{
  list.erase(std::remove_if(list.begin(), list.end(), forgotten_claim<N>),
             list.end());
}

template <size_t N> static void purge(ClaimMap<N> &map)
{
  for (auto bucket= map.begin(); bucket != map.end();)
  {
    drop_forgotten(bucket->second);
    bucket= bucket->second.empty() ? map.erase(bucket) : std::next(bucket);
  }
}

template <size_t N>
static void merge_ended_claims(duckdb::vector<ClaimOf<N>> &list)
{
  for (;;)
  {
    size_t ended= 0, oldest= 0, next= 0;
    for (size_t i= 0; i < list.size(); i++)
    {
      const auto end= list[i].owner->end;
      if (!end)
        continue;
      if (!ended || end < list[oldest].owner->end)
      {
        next= oldest;
        oldest= i;
      }
      else if (ended == 1 || end < list[next].owner->end)
        next= i;
      ended++;
    }
    if (ended <= MOST_ENDED_CLAIMS)
      return;
    list[next].rows|= list[oldest].rows;
    list.erase(list.begin() + oldest);
  }
}

static void claim_rows(duckdb::PhysicalPlan &plan, duckdb::PhysicalOperator &op);

struct Session : duckdb::ClientContextState
{
  RowOwnerRef owner, blocker;
  duckdb::idx_t held_table= 0, changed_vector= 0;
  bool holds_table= false;
  std::bitset<STANDARD_VECTOR_SIZE> changed;

  void claim_changed()
  {
    if (changed.none())
      return;
    auto &list= claims_of(claims, held_table, changed_vector);
    Claim *mine= nullptr;
    for (auto &other : list)
      if (other.owner == owner)
        mine= &other;
    if (mine)
      mine->rows|= changed;
    else
      list.push_back({owner, changed});
    changed.reset();
  }

  void let_table_go()
  {
    if (!holds_table)
      return;
    claim_changed();
    const auto held= held_tables.find(held_table);
    held->second.ended->end= 1;
    held_tables.erase(held);
    holds_table= false;
    owner_ended.notify_all();
  }

  void note_changed_row(int64_t row_id)
  {
    if (row_id >= duckdb::MAX_ROW_ID)
      return;
    const auto vector= duckdb::idx_t(row_id) / STANDARD_VECTOR_SIZE;
    if (vector != changed_vector && changed.any())
    {
      std::lock_guard<std::mutex> guard(mutex);
      claim_changed();
    }
    changed_vector= vector;
    changed.set(duckdb::idx_t(row_id) % STANDARD_VECTOR_SIZE);
  }

  void finish(bool committed)
  {
    std::lock_guard<std::mutex> guard(mutex);
    if (!owner)
      return;
    let_table_go();
    active.erase(active.find(owner->begin));
    if (owner->holds_keys)
      key_holders--;
    owner->end= committed ? timeline++ : ABORTED;
    owner.reset();
    owner_ended.notify_all();
    if (active.empty())
    {
      claims.clear();
      key_claims.clear();
    }
    else if (++finished % 1024 == 0)
    {
      purge(claims);
      purge(key_claims);
    }
  }
  void TransactionBegin(duckdb::MetaTransaction &,
                        duckdb::ClientContext &) override
  {
    std::lock_guard<std::mutex> guard(mutex);
    blocker.reset();
    owner= duckdb::make_shared_ptr<RowOwner>();
    owner->begin= timeline++;
    active.insert(owner->begin);
  }
  void TransactionCommit(duckdb::MetaTransaction &,
                         duckdb::ClientContext &) override
  { finish(true); }
  void TransactionRollback(duckdb::MetaTransaction &,
                           duckdb::ClientContext &) override
  { finish(false); }
  bool CanRequestRebind() override { return true; }
  duckdb::RebindQueryInfo
  OnFinalizePrepare(duckdb::ClientContext &,
                    duckdb::PreparedStatementData &prepared,
                    duckdb::PreparedStatementMode) override
  {
    if (prepared.physical_plan)
      claim_rows(*prepared.physical_plan, prepared.physical_plan->Root());
    return duckdb::RebindQueryInfo::DO_NOT_REBIND;
  }
  ~Session() override { finish(false); }

  void need_owner()
  {
    if (!owner)
    {
      owner= duckdb::make_shared_ptr<RowOwner>();
      active.insert(owner->begin);
    }
  }

  bool whole_table_is_held(duckdb::idx_t table)
  {
    if (held_tables.empty())
      return false;
    const auto held= held_tables.find(table);
    if (held == held_tables.end() || held->second.owner == owner)
      return false;
    blocker= held->second.ended;
    return true;
  }

  bool claim_table(duckdb::idx_t table)
  {
    std::lock_guard<std::mutex> guard(mutex);
    need_owner();
    if (holds_table || held_tables.count(table))
      return false;
    for (auto bucket= claims.lower_bound({table, 0});
         bucket != claims.end() && bucket->first.first == table; ++bucket)
      for (auto &other : bucket->second)
        if (other.owner != owner && !forgotten_claim(other) &&
            (!other.owner->end || other.owner->end > owner->begin))
          return false;
    held_tables[table]= {owner, duckdb::make_shared_ptr<RowOwner>()};
    held_table= table;
    holds_table= true;
    return true;
  }

  template <size_t N>
  duckdb::vector<ClaimOf<N>> &claims_of(ClaimMap<N> &map, duckdb::idx_t table,
                                        duckdb::idx_t block)
  {
    need_owner();
    auto &list= map[{table, block}];
    drop_forgotten(list);
    merge_ended_claims(list);
    return list;
  }

  bool blocks(const RowOwnerRef &other)
  {
    if (other == owner || (other->end && other->end <= owner->begin))
      return false;
    blocker= other;
    return true;
  }

  template <size_t N>
  bool take(duckdb::vector<ClaimOf<N>> &list, const std::bitset<N> &rows,
            bool keep)
  {
    ClaimOf<N> *mine= nullptr;
    for (auto &other : list)
      if (other.owner == owner)
        mine= &other;
      else if ((other.rows & rows).any() && blocks(other.owner))
        return false;
    if (!keep)
      return true;
    if (mine)
      mine->rows|= rows;
    else
      list.push_back({owner, rows});
    return true;
  }

  void claim(duckdb::idx_t table, duckdb::idx_t vector,
             const std::bitset<STANDARD_VECTOR_SIZE> &rows,
             const char *conflict, bool keep= true)
  {
    std::lock_guard<std::mutex> guard(mutex);
    auto &list= claims_of(claims, table, vector);
    if (whole_table_is_held(table) || !take(list, rows, keep))
      throw duckdb::TransactionException(conflict);
  }

  bool claim_key(duckdb::idx_t table, uint64_t key, bool keep)
  {
    std::bitset<KEY_BLOCK> bit;
    bit.set(key % KEY_BLOCK);
    std::lock_guard<std::mutex> guard(mutex);
    if (!keep && !key_claims.count({table, key / KEY_BLOCK}))
      return true;
    if (!take(claims_of(key_claims, table, key / KEY_BLOCK), bit, keep))
      return false;
    if (keep && !owner->holds_keys)
    {
      owner->holds_keys= true;
      key_holders++;
    }
    return true;
  }

  bool claim_row(duckdb::idx_t table, int64_t row_id)
  {
    if (row_id >= duckdb::MAX_ROW_ID)
      return true;
    const auto bit= duckdb::idx_t(row_id) % STANDARD_VECTOR_SIZE;
    std::lock_guard<std::mutex> guard(mutex);
    auto &list= claims_of(claims, table,
                          duckdb::idx_t(row_id) / STANDARD_VECTOR_SIZE);
    if (whole_table_is_held(table))
      return false;
    Claim *mine= nullptr;
    for (auto &other : list)
      if (other.owner == owner)
        mine= &other;
      else if (other.rows.test(bit) && blocks(other.owner))
        return false;
    if (!mine)
    {
      list.push_back({owner, {}});
      mine= &list.back();
    }
    mine->rows.set(bit);
    return true;
  }
};

static void claim_ids(Session &session, duckdb::idx_t table,
                      const int64_t *data, size_t count, const char *conflict)
{
  std::bitset<STANDARD_VECTOR_SIZE> rows;
  duckdb::idx_t vector= 0;
  for (size_t i= 0; i < count; i++)
  {
    if (data[i] >= duckdb::MAX_ROW_ID)
      continue;
    const auto next= duckdb::idx_t(data[i]) / STANDARD_VECTOR_SIZE;
    if (next != vector && rows.any())
    {
      session.claim(table, vector, rows, conflict);
      rows.reset();
    }
    vector= next;
    rows.set(data[i] % STANDARD_VECTOR_SIZE);
  }
  if (rows.any())
    session.claim(table, vector, rows, conflict);
}

static const char SESSION[]= "mdb_row_claims";

struct PhysicalClaim : duckdb::PhysicalOperator
{
  duckdb::idx_t table, column;
  const char *conflict;

  PhysicalClaim(duckdb::PhysicalPlan &plan,
                duckdb::vector<duckdb::LogicalType> types,
                duckdb::idx_t cardinality, duckdb::idx_t table,
                duckdb::idx_t column, const char *conflict)
      : PhysicalOperator(plan, duckdb::PhysicalOperatorType::EXTENSION,
                         std::move(types), cardinality),
        table(table), column(column), conflict(conflict)
  {
  }
  bool ParallelOperator() const override { return true; }
  duckdb::OperatorResultType
  Execute(duckdb::ExecutionContext &context, duckdb::DataChunk &input,
          duckdb::DataChunk &chunk, duckdb::GlobalOperatorState &,
          duckdb::OperatorState &) const override
  {
    chunk.Reference(input);
    auto session=
        context.client.registered_state->GetOrCreate<Session>(SESSION);
    duckdb::Vector ids(duckdb::Vector::Ref(input.data[column]));
    ids.Flatten();
    claim_ids(*session, table,
              duckdb::FlatVector::GetData<duckdb::row_t>(ids), input.size(),
              conflict);
    return duckdb::OperatorResultType::NEED_MORE_INPUT;
  }
};

static void claim_rows(duckdb::PhysicalPlan &plan, duckdb::PhysicalOperator &op)
{
  if (op.type == duckdb::PhysicalOperatorType::EXECUTE)
  {
    auto &execute= op.Cast<duckdb::PhysicalExecute>();
    claim_rows(execute.prepared->physical_plan
                   ? *execute.prepared->physical_plan
                   : plan,
               execute.plan);
    return;
  }
  for (auto &child : op.GetChildren())
    claim_rows(plan, const_cast<duckdb::PhysicalOperator &>(child.get()));
  duckdb::idx_t table, column;
  const char *conflict;
  if (op.type == duckdb::PhysicalOperatorType::UPDATE)
  {
    table= op.Cast<duckdb::PhysicalUpdate>().tableref.oid;
    column= op.children[0].get().types.size() - 1;
    conflict= "Conflict on update!";
  }
  else if (op.type == duckdb::PhysicalOperatorType::DELETE_OPERATOR)
  {
    auto &deletion= op.Cast<duckdb::PhysicalDelete>();
    table= deletion.tableref.oid;
    column= deletion.row_id_index;
    conflict= "Conflict on tuple deletion!";
  }
  else
    return;
  auto &child= op.children[0].get();
  if (dynamic_cast<PhysicalClaim *>(&child))
    return;
  auto &claim= plan.Make<PhysicalClaim>(
      child.types, child.estimated_cardinality, table, column, conflict);
  claim.children.push_back(child);
  op.children[0]= claim;
}

struct Connections : duckdb::ExtensionCallback
{
  void OnConnectionOpened(duckdb::ClientContext &context) override
  { context.registered_state->GetOrCreate<Session>(SESSION); }
};

void register_row_claims(duckdb::DatabaseInstance &db)
{
  duckdb::ExtensionCallback::Register(
      duckdb::DBConfig::GetConfig(db),
      duckdb::make_shared_ptr<Connections>());
}

uint64_t table_oid(duckdb::ClientContext &context, const std::string &schema,
                   const std::string &table)
{
  duckdb::idx_t oid= 0;
  context.RunFunctionInTransaction([&]() {
    oid= duckdb::Catalog::GetEntry<duckdb::TableCatalogEntry>(
             context,
             duckdb::QualifiedName(duckdb::Identifier::InvalidCatalog(),
                                   duckdb::Identifier(schema),
                                   duckdb::Identifier(table)))
             .oid;
  });
  return oid;
}

SessionRef row_claims(duckdb::ClientContext &context);

static bool claim_of_handler(Session &session, duckdb::idx_t table,
                             duckdb::idx_t vector, duckdb::idx_t bit, bool keep)
{
  std::bitset<STANDARD_VECTOR_SIZE> rows;
  rows.set(bit);
  try
  {
    session.claim(table, vector, rows, "Conflict on update!", keep);
  }
  catch (const duckdb::TransactionException &)
  {
    return false;
  }
  return true;
}

bool claim_stored_row(duckdb::ClientContext &context, const std::string &schema,
                      const std::string &table, int64_t row_id, bool keep)
{
  if (row_id >= duckdb::MAX_ROW_ID)
    return true;
  return claim_of_handler(*row_claims(context),
                          table_oid(context, schema, table),
                          duckdb::idx_t(row_id) / STANDARD_VECTOR_SIZE,
                          duckdb::idx_t(row_id) % STANDARD_VECTOR_SIZE, keep);
}

bool claim_table(Session &session, uint64_t table)
{ return session.claim_table(table); }

void note_changed_row(Session &session, int64_t row_id)
{ session.note_changed_row(row_id); }

void let_table_go(Session &session)
{
  std::lock_guard<std::mutex> guard(mutex);
  session.let_table_go();
}

bool claim_read_rows(Session &session, uint64_t table, const int64_t *ids,
                     size_t count)
{
  try
  {
    claim_ids(session, table, ids, count, "Conflict on update!");
  }
  catch (const duckdb::TransactionException &)
  {
    return false;
  }
  return true;
}

bool claim_absent_key(Session &session, uint64_t table, uint64_t key,
                      bool keep)
{ return session.claim_key(table, key, keep); }

SessionRef row_claims(duckdb::ClientContext &context)
{ return context.registered_state->GetOrCreate<Session>(SESSION); }

bool claim_row(Session &session, duckdb::idx_t table, int64_t row_id)
{ return session.claim_row(table, row_id); }

bool others_claim_keys(duckdb::ClientContext &context)
{
  if (!key_holders.load(std::memory_order_relaxed))
    return false;
  auto session= context.registered_state->GetOrCreate<Session>(SESSION);
  return key_holders > size_t(session->owner && session->owner->holds_keys);
}

RowOwnerRef take_row_blocker(duckdb::ClientContext &context)
{
  auto session= context.registered_state->Get<Session>(SESSION);
  RowOwnerRef blocker;
  if (session)
  {
    std::lock_guard<std::mutex> guard(mutex);
    blocker= std::move(session->blocker);
    session->blocker.reset();
  }
  return blocker;
}

bool wait_for_row_owner(const RowOwnerRef &owner,
                        std::chrono::milliseconds limit)
{
  std::unique_lock<std::mutex> lock(mutex);
  return owner_ended.wait_for(lock, limit, [&] { return owner->end != 0; });
}

}
