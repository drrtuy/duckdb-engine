#include "duckdb_index_lookup.h"
#include "duckdb_query.h"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/duck_table_entry.hpp"
#include "duckdb/execution/index/art/art.hpp"
#include "duckdb/execution/index/art/art_key.hpp"
#include "duckdb/execution/index/art/iterator.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/storage/data_table.hpp"
#include "duckdb/storage/table/data_table_info.hpp"
#include "duckdb/storage/table/scan_state.hpp"
#include "duckdb/transaction/duck_transaction.hpp"
#include "duckdb/transaction/duck_transaction_manager.hpp"
#include "duckdb/transaction/local_storage.hpp"

#include <mutex>

namespace myduck
{

struct Art_lock_access : duckdb::ART
{
  static duckdb::annotated_mutex &of(const duckdb::BoundIndex &index)
  {
    return const_cast<duckdb::BoundIndex &>(index).*(&Art_lock_access::lock);
  }
};

static bool art_range_scan(const duckdb::ART &art, duckdb::ARTKey &lo,
                           duckdb::ARTKey &hi,
                           duckdb::set<duckdb::row_t> &row_ids)
{
  duckdb::annotated_lock_guard<duckdb::annotated_mutex> guard(
      Art_lock_access::of(art));
  if (!art.tree.HasMetadata())
    return true;
  duckdb::Iterator it(art);
  if (!it.LowerBound(art.tree, lo, true))
    return true;
  duckdb::RowIdSetOutput output(row_ids, STANDARD_VECTOR_SIZE);
  return it.Scan(hi, output, true) == duckdb::ARTScanResult::COMPLETED;
}

int index_scan(duckdb::ClientContext &context, const Index_scan &scan,
               const std::vector<unsigned> &columns,
               const std::vector<std::string> &column_names,
               duckdb::DataChunk &out)
{
  int result= -1;
  if (scan.key_columns.empty() || scan.eq.size() > scan.key_columns.size() ||
      (scan.eq.size() == scan.key_columns.size() &&
       (!scan.lo.IsNull() || !scan.hi.IsNull())))
    return -1;
  try
  {
    context.RunFunctionInTransaction([&]() {
      try
      {
        auto entry= myduck::find_table_entry(context, scan.schema, scan.table);
        if (!entry || entry->type != duckdb::CatalogType::TABLE_ENTRY ||
            !entry->Cast<duckdb::TableCatalogEntry>().IsDuckTable())
          return;
        auto &dt= entry->Cast<duckdb::DuckTableEntry>();
        auto &cols= dt.GetColumns();
        idx_t ncols= cols.LogicalColumnCount();
        if (ncols != cols.PhysicalColumnCount())
          return;
        if (!column_names.empty())
        {
          if (column_names.size() != ncols)
            return;
          for (idx_t i= 0; i < ncols; i++)
            if (!duckdb::StringUtil::CIEquals(
                    cols.GetColumn(duckdb::LogicalIndex(i))
                        .Name()
                        .GetIdentifierName(),
                    column_names[i]))
              return;
        }
        auto &storage= dt.GetStorage();
        auto &transaction= duckdb::DuckTransaction::Get(context, dt.catalog);
        if (duckdb::LocalStorage::Get(transaction).Find(storage))
          return;
        duckdb::unique_ptr<duckdb::StorageLockKey> vacuum_lock;
        if (storage.GetAttached().GetVacuumRebuildIndexThreshold() > 0)
          vacuum_lock= duckdb::DuckTransactionManager::Get(storage.GetAttached())
                           .SharedVacuumLock();
        auto &info= *storage.GetDataTableInfo();
        info.BindIndexes(context, duckdb::ART::TYPE_NAME);
        duckdb::set<duckdb::row_t> row_ids;
        bool found= false;
        for (auto ie : info.GetIndexes().IndexEntries())
        {
          if (ie->GetBindState() != duckdb::IndexBindState::BOUND)
            continue;
          auto handle= ie->GetReadHandle<duckdb::BoundIndex>();
          const duckdb::BoundIndex &index= *handle.operator->();
          if (!(index.GetIndexName() == duckdb::Identifier(scan.index)))
            continue;
          if (index.GetIndexType() != duckdb::ART::TYPE_NAME ||
              !index.IsBound())
            return;
          auto &art= index.Cast<duckdb::ART>();
          idx_t parts= scan.key_columns.size();
          if (art.GetColumnIds().size() != parts ||
              art.unbound_expressions.size() != parts ||
              art.logical_types.size() != parts)
            return;
          for (idx_t i= 0; i < parts; i++)
            if (art.GetColumnIds()[i] != scan.key_columns[i] ||
                art.unbound_expressions[i]->GetExpressionType() !=
                    duckdb::ExpressionType::BOUND_COLUMN_REF)
              return;
          duckdb::ArenaAllocator arena(duckdb::Allocator::Get(context));
          duckdb::ARTKey bound[2];
          for (int b= 0; b < 2; b++)
            for (idx_t i= 0; i < parts; i++)
            {
              const auto &type= art.logical_types[i];
              duckdb::Value v;
              const duckdb::Value &range= b ? scan.hi : scan.lo;
              if (i < scan.eq.size())
                v= scan.eq[i].DefaultCastAs(type);
              else if (i == scan.eq.size() && !range.IsNull())
                v= range.DefaultCastAs(type);
              else
                v= b ? duckdb::Value::MaximumValue(type)
                     : duckdb::Value::MinimumValue(type);
              auto k= duckdb::ARTKey::CreateKey(arena, v, art.storage_version);
              if (i == 0)
                bound[b]= k;
              else
                bound[b].Concat(arena, k);
            }
          std::vector<const duckdb::ART *> arts{&art};
          for (auto type : {duckdb::IndexDeltaType::DELETED_ROWS_IN_USE,
                            duckdb::IndexDeltaType::ADDED_DATA_DURING_CHECKPOINT})
          {
            auto delta= handle.FindDelta(type);
            if (!delta)
              continue;
            if (delta->GetIndexType() != duckdb::ART::TYPE_NAME)
              return;
            arts.push_back(&delta->Cast<duckdb::ART>());
          }
          for (auto *a : arts)
            if (!art_range_scan(*a, bound[0], bound[1], row_ids))
              return;
          found= true;
          break;
        }
        if (!found)
        {
          result= -2;
          return;
        }
        if (row_ids.size() > STANDARD_VECTOR_SIZE)
          return;
        duckdb::vector<duckdb::StorageIndex> ids;
        duckdb::vector<duckdb::LogicalType> types;
        for (unsigned c : columns)
        {
          if (c == INDEX_SCAN_ROWID)
          {
            ids.emplace_back(duckdb::COLUMN_IDENTIFIER_ROW_ID);
            types.push_back(duckdb::LogicalType::ROW_TYPE);
            continue;
          }
          if (c >= ncols)
            return;
          auto &col= cols.GetColumn(duckdb::LogicalIndex(c));
          ids.emplace_back(col.Physical().index);
          types.push_back(col.Type());
        }
        out.Initialize(duckdb::Allocator::Get(context), types);
        if (!row_ids.empty())
        {
          duckdb::Vector rv(duckdb::LogicalType::ROW_TYPE, row_ids.size());
          auto *rp= duckdb::FlatVector::GetDataMutable<duckdb::row_t>(rv);
          idx_t n= 0;
          for (auto r : row_ids)
            rp[n++]= r;
          duckdb::ColumnFetchState fetch_state;
          storage.Fetch(transaction, out, ids, rv, n, fetch_state);
        }
        result= 0;
      }
      catch (std::exception &)
      {
        result= -1;
      }
    });
  }
  catch (std::exception &)
  {
    return -1;
  }
  return result;
}

void column_distinct_counts(duckdb::ClientContext &context,
                            const std::string &schema,
                            const std::string &table,
                            const std::vector<bool> &want,
                            std::vector<unsigned long long> &ndv)
{
  size_t nfields= want.size();
  const std::string &tname= table;
  try
  {
    context.RunFunctionInTransaction([&]() {
      try
      {
        auto entry= myduck::find_table_entry(context, schema, tname);
        if (!entry || entry->type != duckdb::CatalogType::TABLE_ENTRY ||
            !entry->Cast<duckdb::TableCatalogEntry>().IsDuckTable())
          return;
        auto &dt= entry->Cast<duckdb::DuckTableEntry>();
        if (dt.GetColumns().LogicalColumnCount() != nfields)
          return;
        for (size_t i= 0; i < nfields; i++)
        {
          if (!want[i])
            continue;
          auto st= dt.GetStatistics(context, (duckdb::column_t) i);
          if (st)
            ndv[i]= st->GetDistinctCount();
        }
      }
      catch (std::exception &)
      {
      }
    });
  }
  catch (std::exception &)
  {
  }
}

}
