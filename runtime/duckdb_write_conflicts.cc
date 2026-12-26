#include <my_global.h>

#undef UNKNOWN

#include "duckdb_direct_dml.h"
#include "duckdb_foreign_key_claims.h"

#include "duckdb.hpp"
#include "duckdb/common/exception/transaction_exception.hpp"
#include "duckdb/storage/data_table.hpp"
#include "duckdb/storage/table/delete_state.hpp"
#include "duckdb/storage/table/row_group.hpp"
#include "duckdb/storage/table/row_group_collection.hpp"
#include "duckdb/storage/table/row_group_segment_tree.hpp"
#include "duckdb/storage/table/standard_column_data.hpp"
#include "duckdb/storage/table/update_segment.hpp"
#include "duckdb/transaction/duck_transaction.hpp"
#include "duckdb/transaction/duck_transaction_manager.hpp"
#include "duckdb/transaction/update_info.hpp"

#include <bitset>
#include <vector>

/*
  DuckDB finds a conflict between two UPDATEs of the same column and between
  two DELETEs of the same row. It does not compare an UPDATE with a DELETE, nor
  UPDATEs of different columns, so a change that another transaction committed
  could vanish: a batched UPDATE deletes the row and inserts it with the values
  that it has read. Both functions below are called instead of those of DuckDB
  (see --wrap in runtime/CMakeLists.txt) and look for a change of the same rows
  that the transaction does not see. They look after they have written, so of
  two transactions at the same time at least one sees the other.
*/

#define DELETE_SYMBOL                                                          \
  "_ZN6duckdb9DataTable6DeleteERNS_16TableDeleteStateERNS_13ClientCon" \
  "textERNS_14DuckTableEntryERNS_6VectorEm"
#define UPDATE_SYMBOL                                                          \
  "_ZN6duckdb9DataTable6UpdateERNS_16TableUpdateStateERNS_13ClientCon" \
  "textERNS_14DuckTableEntryERNS_6VectorERKNS_6vectorINS_13PhysicalIn" \
  "dexELb1ESaISA_EEERNS_9DataChunkE"

namespace myduck
{

struct TextChanges : duckdb::ClientContextState
{
  std::atomic<uint64_t> found{0}, changed{0};
};

static const char TEXT_CHANGES[]= "mdb_text_changes";

CountTextChanges::CountTextChanges(duckdb::ClientContext &context)
    : context(context)
{
  context.registered_state->Insert(TEXT_CHANGES,
                                   duckdb::make_shared_ptr<TextChanges>());
}

CountTextChanges::~CountTextChanges()
{
  context.registered_state->Remove(TEXT_CHANGES);
}

uint64_t CountTextChanges::changes(uint64_t found, bool &retry) const
{
  const auto state= context.registered_state->Get<TextChanges>(TEXT_CHANGES);
  retry|= state->found != found;
  return state->changed;
}

struct TextUpdate
{
  duckdb::idx_t column;
  duckdb::string_t value;
  uint64_t found= 0, changed= 0;
};

struct Rows
{
  const duckdb::row_t *first, *end;
  duckdb::idx_t start;

  std::bitset<STANDARD_VECTOR_SIZE> positions() const
  {
    std::bitset<STANDARD_VECTOR_SIZE> result;
    for (auto id= first; id < end; id++)
      result.set(*id - start);
    return result;
  }
};

/* Access to members that DuckDB keeps private: an explicit instantiation of a
   template may name them */
template <class Tag, typename Tag::type Member>
struct Reveal
{
  friend typename Tag::type member(Tag) { return Member; }
};

struct TransactionLock
{
  using type= duckdb::mutex duckdb::DuckTransactionManager::*;
  friend type member(TransactionLock);
};
struct ActiveTransactions
{
  using type= duckdb::vector<duckdb::unique_ptr<duckdb::DuckTransaction>>
      duckdb::DuckTransactionManager::*;
  friend type member(ActiveTransactions);
};
template struct Reveal<TransactionLock,
                       &duckdb::DuckTransactionManager::transaction_lock>;
template struct Reveal<ActiveTransactions,
                       &duckdb::DuckTransactionManager::active_transactions>;

struct ColumnUpdates
{
  using type= duckdb::unique_ptr<duckdb::UpdateSegment> duckdb::ColumnData::*;
  friend type member(ColumnUpdates);
};
struct ColumnUpdatesLock
{
  using type= duckdb::mutex duckdb::ColumnData::*;
  friend type member(ColumnUpdatesLock);
};
struct SegmentLock
{
  using type= duckdb::StorageLock duckdb::UpdateSegment::*;
  friend type member(SegmentLock);
};
struct SegmentRoot
{
  using type= duckdb::unique_ptr<duckdb::UpdateNode> duckdb::UpdateSegment::*;
  friend type member(SegmentRoot);
};
struct ColumnValidity
{
  using type= duckdb::shared_ptr<duckdb::ValidityColumnData>
      duckdb::StandardColumnData::*;
  friend type member(ColumnValidity);
};
template struct Reveal<ColumnValidity, &duckdb::StandardColumnData::validity>;
template struct Reveal<ColumnUpdates, &duckdb::ColumnData::updates>;
template struct Reveal<ColumnUpdatesLock, &duckdb::ColumnData::update_lock>;
template struct Reveal<SegmentLock, &duckdb::UpdateSegment::lock>;
template struct Reveal<SegmentRoot, &duckdb::UpdateSegment::root>;

static bool updated_by_others(duckdb::ColumnData &column, duckdb::idx_t vector,
                              const Rows &rows, const duckdb::SnapshotView &view,
                              TextUpdate *text= nullptr)
{
  duckdb::UpdateSegment *updates;
  {
    duckdb::lock_guard<duckdb::mutex> guard(column.*member(ColumnUpdatesLock()));
    updates= (column.*member(ColumnUpdates())).get();
  }
  if (!updates)
    return false;
  auto lock= ((*updates).*member(SegmentLock())).GetSharedLock();
  auto &root= (*updates).*member(SegmentRoot());
  if (!root || vector >= root->info.size() || !root->info[vector].IsSet())
    return false;
  auto base= root->info[vector].Pin();
  for (auto next= duckdb::UpdateInfo::Get(base).next; next.IsSet();)
  {
    auto pin= next.Pin();
    auto &info= duckdb::UpdateInfo::Get(pin);
    const auto version= info.version_number.load();
    if (text && version == view.transaction_id)
    {
      bool matched[STANDARD_VECTOR_SIZE]= {};
      for (auto id= rows.first; id < rows.end; id++)
        matched[*id - rows.start]= true;
      const auto *tuples= info.GetTuples();
      const auto *before= info.GetData<duckdb::string_t>();
      uint64_t changed= 0;
      for (duckdb::idx_t i= 0; i < info.N; i++)
        changed+= matched[tuples[i]] && before[i] != text->value;
      text->changed+= changed;
    }
    if (!view.Sees(version))
    {
      const auto changed= rows.positions();
      const auto *tuples= info.GetTuples();
      for (duckdb::idx_t i= 0; i < info.N; i++)
        if (changed[tuples[i]])
          return true;
    }
    next= info.next;
  }
  return false;
}

static bool updated_by_others(duckdb::RowGroup &row_group, duckdb::idx_t vector,
                              const Rows &rows, const duckdb::SnapshotView &view)
{
  for (duckdb::idx_t i= 0; i < row_group.GetColumnCount(); i++)
  {
    auto &column= row_group.GetRawColumnData(i);
    if (updated_by_others(column, vector, rows, view))
      return true;
    auto *standard= dynamic_cast<duckdb::StandardColumnData *>(&column);
    if (!standard)
      continue;
    auto &validity= (*standard).*member(ColumnValidity());
    if (validity && updated_by_others(*validity, vector, rows, view))
      return true;
  }
  return false;
}

static bool deleted(duckdb::RowGroup &row_group, duckdb::idx_t vector,
                    duckdb::idx_t count, const Rows &rows)
{
  const duckdb::TransactionData everything(
      0, duckdb::VisibilityBound::Before(duckdb::NOT_DELETED_ID));
  duckdb::SelectionVector visible(count);
  const auto n= row_group.GetSelVector(everything, vector, visible, count);
  if (n == count)
    return false;
  bool present[STANDARD_VECTOR_SIZE]= {};
  for (duckdb::idx_t i= 0; i < n; i++)
    present[visible.get_index(i)]= true;
  for (auto id= rows.first; id < rows.end; id++)
    if (!present[*id - rows.start])
      return true;
  return false;
}

static void check_rows(duckdb::DataTable &table, duckdb::ClientContext &context,
                       const duckdb::row_t *ids, size_t count, bool are_deleted,
                       TextUpdate *text= nullptr)
{
  auto &transaction= duckdb::DuckTransaction::Get(context, table.db);
  const auto view= transaction.GetSnapshotView();
  auto &manager= duckdb::DuckTransactionManager::Get(table.db);
  bool alone= false;
  {
    std::unique_lock<duckdb::mutex> lock(manager.*member(TransactionLock()),
                                         std::try_to_lock);
    if (lock.owns_lock() && view.Sees(manager.GetLastCommit()))
    {
      const auto &active= manager.*member(ActiveTransactions());
      alone= active.size() == 1 && active.front().get() == &transaction;
      if (alone && !text)
        return;
    }
  }
  auto tree= table.GetRowGroupCollection()->GetRowGroups();
  for (size_t i= 0; i < count;)
  {
    if (ids[i] >= duckdb::MAX_ROW_ID)
    {
      i++;
      continue;
    }
    auto node= tree->GetSegment(duckdb::idx_t(ids[i]));
    const auto group_start= node->GetRowStart();
    const auto vector= (ids[i] - group_start) / STANDARD_VECTOR_SIZE;
    const auto start= group_start + vector * STANDARD_VECTOR_SIZE;
    const duckdb::idx_t end=
        std::min<duckdb::idx_t>(start + STANDARD_VECTOR_SIZE, node->GetRowEnd());
    const auto *first= ids + i;
    do
      i++;
    while (i < count && duckdb::idx_t(ids[i]) >= start &&
           duckdb::idx_t(ids[i]) < end);
    const Rows rows{first, ids + i, start};
    auto &row_group= node->GetNode();
    if (text)
    {
      text->found+= rows.end - rows.first;
      updated_by_others(row_group.GetRawColumnData(text->column), vector, rows,
                        view, text);
    }
    if (alone)
      continue;
    if (updated_by_others(row_group, vector, rows, view))
      throw duckdb::TransactionException(
          "Conflict on %s: another transaction has changed the row",
          are_deleted ? "tuple deletion" : "update");
    if (!are_deleted && deleted(row_group, vector, end - start, rows))
      throw duckdb::TransactionException(
          "Conflict on update: another transaction has deleted the row");
  }
}

static std::vector<duckdb::row_t> row_ids(duckdb::Vector &ids,
                                          duckdb::idx_t count)
{
  ids.Flatten();
  const auto *data= duckdb::FlatVector::GetData<duckdb::row_t>(ids);
  return std::vector<duckdb::row_t>(data, data + count);
}

duckdb::idx_t duckdb_delete(duckdb::DataTable *table,
                            duckdb::TableDeleteState &state,
                            duckdb::ClientContext &context,
                            duckdb::DuckTableEntry &entry, duckdb::Vector &ids,
                            duckdb::idx_t count)
    asm("__real_" DELETE_SYMBOL);
duckdb::idx_t checked_delete(duckdb::DataTable *table,
                             duckdb::TableDeleteState &state,
                             duckdb::ClientContext &context,
                             duckdb::DuckTableEntry &entry, duckdb::Vector &ids,
                             duckdb::idx_t count)
    asm("__wrap_" DELETE_SYMBOL);

duckdb::idx_t checked_delete(duckdb::DataTable *table,
                             duckdb::TableDeleteState &state,
                             duckdb::ClientContext &context,
                             duckdb::DuckTableEntry &entry, duckdb::Vector &ids,
                             duckdb::idx_t count)
{
  const auto rows= row_ids(ids, count);
  note_deleted_rows(context, entry);
  const auto own_claims= own_parent_claims(context);
  std::shared_lock<std::shared_mutex> claims;
  if (state.has_delete_constraints)
    claims= keep_parent_claims();
  const auto deleted= duckdb_delete(table, state, context, entry, ids, count);
  check_rows(*table, context, rows.data(), rows.size(), true);
  if (state.has_delete_constraints &&
      claimed_by_others(own_claims.get(), *table, rows))
    throw duckdb::TransactionException(
        "Conflict on tuple deletion: another transaction refers to the row");
  return deleted;
}

void duckdb_update(duckdb::DataTable *table, duckdb::TableUpdateState &state,
                   duckdb::ClientContext &context, duckdb::DuckTableEntry &entry,
                   duckdb::Vector &ids,
                   const duckdb::vector<duckdb::PhysicalIndex> &columns,
                   duckdb::DataChunk &updates) asm("__real_" UPDATE_SYMBOL);
void checked_update(duckdb::DataTable *table, duckdb::TableUpdateState &state,
                    duckdb::ClientContext &context,
                    duckdb::DuckTableEntry &entry, duckdb::Vector &ids,
                    const duckdb::vector<duckdb::PhysicalIndex> &columns,
                    duckdb::DataChunk &updates) asm("__wrap_" UPDATE_SYMBOL);

void checked_update(duckdb::DataTable *table, duckdb::TableUpdateState &state,
                    duckdb::ClientContext &context,
                    duckdb::DuckTableEntry &entry, duckdb::Vector &ids,
                    const duckdb::vector<duckdb::PhysicalIndex> &columns,
                    duckdb::DataChunk &updates)
{
  ids.Flatten();
  duckdb_update(table, state, context, entry, ids, columns, updates);
  const auto *rows= duckdb::FlatVector::GetData<duckdb::row_t>(ids);
  const auto count= updates.size();
  if (columns.size() == 1 && count &&
      updates.data[0].GetType().id() == duckdb::LogicalTypeId::VARCHAR)
    if (auto counts= context.registered_state->Get<TextChanges>(TEXT_CHANGES))
    {
      const auto value= updates.data[0].GetValue(0);
      if (!value.IsNull())
      {
        TextUpdate text{columns[0].index,
                        duckdb::string_t(duckdb::StringValue::Get(value))};
        check_rows(*table, context, rows, count, false, &text);
        counts->found+= text.found;
        counts->changed+= text.changed;
        return;
      }
    }
  check_rows(*table, context, rows, count, false);
}

} // namespace myduck
