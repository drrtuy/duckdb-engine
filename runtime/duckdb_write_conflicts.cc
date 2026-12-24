#include <my_global.h>

#undef UNKNOWN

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

using Rows= std::bitset<STANDARD_VECTOR_SIZE>;

/* Access to members that DuckDB keeps private: an explicit instantiation of a
   template may name them */
template <class Tag, typename Tag::type Member>
struct Reveal
{
  friend typename Tag::type member(Tag) { return Member; }
};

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
                              const Rows &rows, const duckdb::SnapshotView &view)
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
    if (!view.Sees(info.version_number.load()))
    {
      const auto *tuples= info.GetTuples();
      for (duckdb::idx_t i= 0; i < info.N; i++)
        if (rows[tuples[i]])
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

static bool deleted(duckdb::RowGroup &row_group,
                    const std::vector<duckdb::idx_t> &offsets)
{
  const duckdb::TransactionData everything(
      0, duckdb::VisibilityBound::Before(duckdb::NOT_DELETED_ID));
  duckdb::SelectionVector visible(offsets.size());
  return row_group.Fetch(everything, offsets.data(), offsets.size(), visible) !=
         offsets.size();
}

static void check_rows(duckdb::DataTable &table, duckdb::ClientContext &context,
                       const std::vector<duckdb::row_t> &ids, bool are_deleted)
{
  const auto view=
      duckdb::DuckTransaction::Get(context, table.db).GetSnapshotView();
  auto tree= table.GetRowGroupCollection()->GetRowGroups();
  std::vector<duckdb::idx_t> offsets;
  for (size_t i= 0; i < ids.size();)
  {
    if (ids[i] >= duckdb::MAX_ROW_ID)
    {
      i++;
      continue;
    }
    auto node= tree->GetSegment(duckdb::idx_t(ids[i]));
    const duckdb::idx_t start=
        node->GetRowStart() + (ids[i] - node->GetRowStart()) /
                                  STANDARD_VECTOR_SIZE * STANDARD_VECTOR_SIZE;
    const duckdb::idx_t end=
        std::min<duckdb::idx_t>(start + STANDARD_VECTOR_SIZE, node->GetRowEnd());
    Rows rows;
    offsets.clear();
    for (; i < ids.size() && duckdb::idx_t(ids[i]) >= start &&
           duckdb::idx_t(ids[i]) < end;
         i++)
    {
      rows.set(ids[i] - start);
      offsets.push_back(ids[i] - node->GetRowStart());
    }
    auto &row_group= node->GetNode();
    if (updated_by_others(row_group,
                          (start - node->GetRowStart()) / STANDARD_VECTOR_SIZE,
                          rows, view))
      throw duckdb::TransactionException(
          "Conflict on %s: another transaction has changed the row",
          are_deleted ? "tuple deletion" : "update");
    if (!are_deleted && deleted(row_group, offsets))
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
  check_rows(*table, context, rows, true);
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
  const auto rows= row_ids(ids, updates.size());
  duckdb_update(table, state, context, entry, ids, columns, updates);
  check_rows(*table, context, rows, false);
}

} // namespace myduck
