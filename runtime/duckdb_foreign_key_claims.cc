#include <my_global.h>

#undef UNKNOWN

#include "duckdb_foreign_key_claims.h"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/duck_table_entry.hpp"
#include "duckdb/common/exception/transaction_exception.hpp"
#include "duckdb/common/types/conflict_manager.hpp"
#include "duckdb/common/types/constraint_conflict_info.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/parser/constraints/foreign_key_constraint.hpp"
#include "duckdb/planner/constraints/bound_foreign_key_constraint.hpp"
#include "duckdb/storage/table/append_state.hpp"
#include "duckdb/storage/table/data_table_info.hpp"
#include "duckdb/storage/table/row_group.hpp"
#include "duckdb/storage/table/row_group_collection.hpp"
#include "duckdb/storage/table/row_group_segment_tree.hpp"
#include "duckdb/transaction/duck_transaction.hpp"
#include "duckdb/transaction/local_storage.hpp"

#include <algorithm>
#include <atomic>
#include <bitset>
#include <map>
#include <mutex>
#include <set>
#include <unordered_map>

#define VERIFY_SYMBOL                                                         \
  "_ZN6duckdb9DataTable23VerifyAppendConstraintsERNS_15Constraint"            \
  "StateERNS_13ClientContextERNS_9DataChunkENS_12optional_ptrINS_"            \
  "17LocalTableStorageELb1EEENS7_INS_15ConflictManagerELb1EEE"
#define APPEND_SYMBOL                                                         \
  "_ZN6duckdb9DataTable11LocalAppendERNS_14DuckTableEntryERNS_13C"            \
  "lientContextERNS_9DataChunkERKNS_6vectorINS_10unique_ptrINS_15"            \
  "BoundConstraintESt14default_deleteIS9_ELb1EEELb1ESaISC_EEEb"
#define REPLACE_SYMBOL                                                        \
  "_ZN6duckdb9DataTable11LocalAppendERNS_14DuckTableEntryERNS_13C"            \
  "lientContextERNS_9DataChunkERKNS_6vectorINS_10unique_ptrINS_15"            \
  "BoundConstraintESt14default_deleteIS9_ELb1EEELb1ESaISC_EEERNS_"            \
  "6VectorES6_"
#define APPEND_NEXT_SYMBOL                                                    \
  "_ZN6duckdb9DataTable11LocalAppendERNS_16LocalAppendStateERNS_1"            \
  "4DuckTableEntryERNS_13ClientContextERNS_9DataChunkEb"

namespace myduck
{

using Constraints=
    duckdb::vector<duckdb::unique_ptr<duckdb::BoundConstraint>>;

static std::shared_mutex claims_mutex;

/* The parent rows that a transaction refers to */
class ParentClaims : public duckdb::ClientContextState
{
  using Rows= std::bitset<STANDARD_VECTOR_SIZE>;
  struct Table
  {
    duckdb::shared_ptr<duckdb::DataTableInfo> info;
    std::unordered_map<duckdb::idx_t, Rows> rows;
  };

  std::mutex m_mutex;
  std::map<const duckdb::DataTableInfo *, Table> m_tables;

  void release()
  {
    frees_parents= false;
    {
      std::lock_guard<std::mutex> guard(m_mutex);
      if (m_tables.empty())
        return;
    }
    std::unique_lock<std::shared_mutex> lock(claims_mutex);
    std::lock_guard<std::mutex> guard(m_mutex);
    m_tables.clear();
  }

public:
  std::atomic<bool> frees_parents{false};

  static std::set<ParentClaims *> all;

  ParentClaims()
  {
    std::unique_lock<std::shared_mutex> lock(claims_mutex);
    all.insert(this);
  }
  ~ParentClaims() override
  {
    std::unique_lock<std::shared_mutex> lock(claims_mutex);
    all.erase(this);
  }
  void TransactionCommit(duckdb::MetaTransaction &,
                         duckdb::ClientContext &) override
  {
    release();
  }
  void TransactionRollback(duckdb::MetaTransaction &,
                           duckdb::ClientContext &) override
  {
    release();
  }

  static duckdb::shared_ptr<ParentClaims> of(duckdb::ClientContext &context)
  {
    auto claims= context.registered_state->Get<ParentClaims>(KEY);
    return claims ? claims
                  : context.registered_state->GetOrCreate<ParentClaims>(KEY);
  }
  static duckdb::shared_ptr<ParentClaims>
  existing(duckdb::ClientContext &context)
  {
    return context.registered_state->Get<ParentClaims>(KEY);
  }

  bool has_parents()
  {
    std::lock_guard<std::mutex> guard(m_mutex);
    return !m_tables.empty();
  }

  void add(duckdb::DataTable &table, const std::vector<duckdb::row_t> &ids)
  {
    auto info= table.GetDataTableInfo();
    std::lock_guard<std::mutex> guard(m_mutex);
    auto &claimed= m_tables[info.get()];
    claimed.info= info;
    for (const auto id : ids)
      claimed.rows[id / STANDARD_VECTOR_SIZE].set(id % STANDARD_VECTOR_SIZE);
  }

  bool has(duckdb::DataTable &table, const std::vector<duckdb::row_t> &ids)
  {
    const auto info= table.GetDataTableInfo();
    std::lock_guard<std::mutex> guard(m_mutex);
    for (const auto &[claimed_info, claimed] : m_tables)
    {
      const bool same= claimed_info == info.get();
      if (!same && (claimed.info->GetTableName() != info->GetTableName() ||
                    claimed.info->GetSchemaName() != info->GetSchemaName()))
        continue;
      if (!same)
        return true;
      for (const auto id : ids)
      {
        if (id >= duckdb::MAX_ROW_ID)
          continue;
        const auto found= claimed.rows.find(id / STANDARD_VECTOR_SIZE);
        if (found != claimed.rows.end() &&
            found->second[id % STANDARD_VECTOR_SIZE])
          return true;
      }
    }
    return false;
  }

private:
  static inline const std::string KEY= "mdb_parent_claims";
};

std::set<ParentClaims *> ParentClaims::all;

std::shared_lock<std::shared_mutex> keep_parent_claims()
{
  return std::shared_lock<std::shared_mutex>(claims_mutex);
}

duckdb::shared_ptr<duckdb::ClientContextState>
own_parent_claims(duckdb::ClientContext &context)
{
  return ParentClaims::existing(context);
}

bool refers_to_parents(duckdb::ClientContext &context)
{
  const auto own= ParentClaims::existing(context);
  return own && own->has_parents();
}

bool frees_parents(duckdb::ClientContext &context)
{
  const auto own= ParentClaims::existing(context);
  return own && own->frees_parents;
}

void note_deleted_rows(duckdb::ClientContext &context,
                       const duckdb::DuckTableEntry &table)
{
  for (const auto &constraint : table.GetConstraints())
    if (constraint->type == duckdb::ConstraintType::FOREIGN_KEY &&
        constraint->Cast<duckdb::ForeignKeyConstraint>().info.IsAppendConstraint())
    {
      ParentClaims::of(context)->frees_parents= true;
      return;
    }
}

bool claimed_by_others(const duckdb::ClientContextState *own,
                       duckdb::DataTable &parent,
                       const std::vector<duckdb::row_t> &ids)
{
  return std::any_of(ParentClaims::all.begin(), ParentClaims::all.end(),
                     [&](ParentClaims *others) {
                       return others != own && others->has(parent, ids);
                     });
}

static bool all_live(duckdb::DataTable &table, std::vector<duckdb::row_t> ids)
{
  std::sort(ids.begin(), ids.end());
  ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
  const duckdb::TransactionData views[]= {
      {0, duckdb::VisibilityBound::Before(duckdb::NOT_DELETED_ID)},
      {0, duckdb::VisibilityBound::Before(duckdb::TRANSACTION_ID_START)}};
  auto tree= table.GetRowGroupCollection()->GetRowGroups();
  std::vector<duckdb::idx_t> offsets;
  for (size_t i= 0; i < ids.size();)
  {
    duckdb::optional_ptr<duckdb::SegmentNode<duckdb::RowGroup>> node;
    {
      auto lock= tree->Lock();
      duckdb::idx_t index;
      if (!tree->TryGetSegmentIndex(lock, ids[i], index))
        return false;
      node= tree->GetSegmentByIndex(lock, index);
    }
    const duckdb::idx_t start=
        node->GetRowStart() + (ids[i] - node->GetRowStart()) /
                                  STANDARD_VECTOR_SIZE * STANDARD_VECTOR_SIZE;
    const duckdb::idx_t end=
        std::min<duckdb::idx_t>(start + STANDARD_VECTOR_SIZE, node->GetRowEnd());
    offsets.clear();
    for (; i < ids.size() && duckdb::idx_t(ids[i]) < end; i++)
      offsets.push_back(ids[i] - node->GetRowStart());
    duckdb::SelectionVector visible(offsets.size());
    for (const auto &view : views)
      if (node->GetNode().Fetch(view, offsets.data(), offsets.size(),
                                visible) != offsets.size())
        return false;
  }
  return true;
}

static void
claim_parents(duckdb::ClientContext &context, duckdb::DataTable &child,
              const Constraints &constraints,
              duckdb::DataChunk &chunk)
{
  const duckdb::idx_t count= chunk.size();
  if (!count)
    return;
  for (const auto &constraint : constraints)
  {
    if (constraint->type != duckdb::ConstraintType::FOREIGN_KEY)
      continue;
    const auto &key=
        constraint->Cast<duckdb::BoundForeignKeyConstraint>().info;
    if (!key.IsAppendConstraint())
      continue;
    auto &parent_entry= duckdb::Catalog::GetEntry<duckdb::TableCatalogEntry>(
        context, duckdb::QualifiedName::FromCatalogSchema(
                     child.db.GetName(), child.GetDataTableInfo()->GetSchemaPath(),
                     key.table));
    duckdb::vector<duckdb::LogicalType> types;
    for (const auto &column : parent_entry.GetColumns().Physical())
      types.emplace_back(column.Type());
    duckdb::DataChunk parents;
    parents.InitializeEmpty(types);
    for (size_t i= 0; i < key.fk_keys.size(); i++)
      parents.data[key.pk_keys[i].index].Reference(
          chunk.data[key.fk_keys[i].index]);

    auto &parent= parent_entry.GetStorage();
    auto &local_storage= duckdb::LocalStorage::Get(context, child.db);
    const auto own_changes= local_storage.GetStorage(parent);
    const duckdb::optional_ptr<const duckdb::TableIndexList> own_deletes=
        own_changes ? &own_changes->delete_indexes : nullptr;
    const duckdb::unordered_set<duckdb::column_t> no_columns;
    duckdb::ConflictInfo any_index(no_columns, false);
    const auto look_up= [&](duckdb::TableIndexList &indexes,
                            duckdb::ConflictManager &found) {
      found.SetMode(duckdb::ConflictManagerMode::SCAN);
      indexes.VerifyForeignKey(own_deletes, key.pk_keys, parents, found);
    };

    duckdb::ConflictManager found(duckdb::VerifyExistenceType::APPEND_FK, count,
                                  &any_index);
    look_up(parent.GetDataTableInfo()->GetIndexes(), found);
    std::vector<duckdb::row_t> ids;
    if (found.HasConflicts())
    {
      found.FinalizeGlobal(duckdb::DuckTransaction::Get(context, child.db),
                           parent);
      const auto *rows=
          duckdb::FlatVector::GetData<duckdb::row_t>(found.GetRowIds());
      for (duckdb::idx_t i= 0; i < found.ConflictCount(); i++)
        if (rows[i] >= 0)
          ids.push_back(rows[i]);
    }
    if (!ids.empty())
      ParentClaims::of(context)->add(parent, ids);
    bool all_there= ids.empty() || all_live(parent, ids);

    if (all_there && found.ConflictCount() < count)
    {
      duckdb::ConflictManager own(duckdb::VerifyExistenceType::APPEND_FK, count,
                                  &any_index);
      if (own_changes)
        look_up(local_storage.GetIndexes(context, parent), own);
      for (duckdb::idx_t i= 0; all_there && i < count; i++)
        all_there=
            (found.HasConflicts() && found.GetFirstValidity().RowIsValid(i)) ||
            (own.HasConflicts() && own.GetFirstValidity().RowIsValid(i));
    }
    if (!all_there)
      throw duckdb::TransactionException(
          "Conflict on insert: another transaction has deleted the parent row");
  }
}

void duckdb_append(duckdb::DataTable *table, duckdb::DuckTableEntry &entry,
                   duckdb::ClientContext &context, duckdb::DataChunk &chunk,
                   const Constraints &constraints,
                   bool unsafe) asm("__real_" APPEND_SYMBOL);
void checked_append(duckdb::DataTable *table, duckdb::DuckTableEntry &entry,
                    duckdb::ClientContext &context, duckdb::DataChunk &chunk,
                    const Constraints &constraints,
                    bool unsafe) asm("__wrap_" APPEND_SYMBOL);

void checked_append(duckdb::DataTable *table, duckdb::DuckTableEntry &entry,
                    duckdb::ClientContext &context, duckdb::DataChunk &chunk,
                    const Constraints &constraints, bool unsafe)
{
  duckdb_append(table, entry, context, chunk, constraints, unsafe);
  if (!unsafe)
    claim_parents(context, *table, constraints, chunk);
}

void duckdb_replace(duckdb::DataTable *table, duckdb::DuckTableEntry &entry,
                    duckdb::ClientContext &context, duckdb::DataChunk &chunk,
                    const Constraints &constraints, duckdb::Vector &ids,
                    duckdb::DataChunk &old) asm("__real_" REPLACE_SYMBOL);
void checked_replace(duckdb::DataTable *table, duckdb::DuckTableEntry &entry,
                     duckdb::ClientContext &context, duckdb::DataChunk &chunk,
                     const Constraints &constraints, duckdb::Vector &ids,
                     duckdb::DataChunk &old) asm("__wrap_" REPLACE_SYMBOL);

void checked_replace(duckdb::DataTable *table, duckdb::DuckTableEntry &entry,
                     duckdb::ClientContext &context, duckdb::DataChunk &chunk,
                     const Constraints &constraints, duckdb::Vector &ids,
                     duckdb::DataChunk &old)
{
  duckdb_replace(table, entry, context, chunk, constraints, ids, old);
  claim_parents(context, *table, constraints, chunk);
}

void duckdb_append_next(duckdb::DataTable *table,
                        duckdb::LocalAppendState &state,
                        duckdb::DuckTableEntry &entry,
                        duckdb::ClientContext &context,
                        duckdb::DataChunk &chunk,
                        bool unsafe) asm("__real_" APPEND_NEXT_SYMBOL);
void checked_append_next(duckdb::DataTable *table,
                         duckdb::LocalAppendState &state,
                         duckdb::DuckTableEntry &entry,
                         duckdb::ClientContext &context,
                         duckdb::DataChunk &chunk,
                         bool unsafe) asm("__wrap_" APPEND_NEXT_SYMBOL);

void checked_append_next(duckdb::DataTable *table,
                         duckdb::LocalAppendState &state,
                         duckdb::DuckTableEntry &entry,
                         duckdb::ClientContext &context,
                         duckdb::DataChunk &chunk, bool unsafe)
{
  duckdb_append_next(table, state, entry, context, chunk, unsafe);
  if (!unsafe)
    claim_parents(context, *table, state.constraint_state->bound_constraints,
                  chunk);
}

void duckdb_verify(duckdb::DataTable *table, duckdb::ConstraintState &state,
                   duckdb::ClientContext &context, duckdb::DataChunk &chunk,
                   duckdb::optional_ptr<duckdb::LocalTableStorage> storage,
                   duckdb::optional_ptr<duckdb::ConflictManager> manager)
    asm("__real_" VERIFY_SYMBOL);
void checked_verify(duckdb::DataTable *table, duckdb::ConstraintState &state,
                    duckdb::ClientContext &context, duckdb::DataChunk &chunk,
                    duckdb::optional_ptr<duckdb::LocalTableStorage> storage,
                    duckdb::optional_ptr<duckdb::ConflictManager> manager)
    asm("__wrap_" VERIFY_SYMBOL);

void checked_verify(duckdb::DataTable *table, duckdb::ConstraintState &state,
                    duckdb::ClientContext &context, duckdb::DataChunk &chunk,
                    duckdb::optional_ptr<duckdb::LocalTableStorage> storage,
                    duckdb::optional_ptr<duckdb::ConflictManager> manager)
{
  duckdb_verify(table, state, context, chunk, storage, manager);
  claim_parents(context, *table, state.bound_constraints, chunk);
}

} // namespace myduck
