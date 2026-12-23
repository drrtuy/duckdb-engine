#include <my_global.h>

#undef UNKNOWN

#include "duckdb_table_changes.h"
#include "duckdb_manager.h"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/transaction/meta_transaction.hpp"
#include "duckdb/transaction/transaction.hpp"

#include <map>
#include <mutex>
#include <vector>

namespace myduck
{

using Columns= std::vector<std::pair<std::string, duckdb::LogicalType>>;

static duckdb::optional_ptr<duckdb::TableCatalogEntry>
find_table(duckdb::ClientContext &context, const std::string &db,
           const std::string &table)
{
  return duckdb::Catalog::GetEntry<duckdb::TableCatalogEntry>(
      context,
      duckdb::QualifiedName(
          duckdb::Identifier::InvalidCatalog(), duckdb::Identifier(db),
          duckdb::Identifier(table)),
      duckdb::OnEntryNotFound::RETURN_NULL);
}

static Columns columns_of(const duckdb::TableCatalogEntry &entry)
{
  Columns columns;
  for (const auto &column : entry.GetColumns().Logical())
    columns.emplace_back(column.Name().GetIdentifierName(), column.Type());
  return columns;
}

bool has_snapshot(duckdb::Connection &con)
{
  auto &context= *con.context;
  if (!context.transaction.HasActiveTransaction())
    return false;
  auto &databases= duckdb::DatabaseManager::Get(context);
  auto database= databases.GetDatabase(
      context, duckdb::DatabaseManager::GetDefaultDatabase(context));
  return database &&
         context.transaction.ActiveTransaction().TryGetTransaction(*database);
}

static std::mutex replaced_mutex;
static uint64_t replaced_count= 0;
static std::map<std::pair<std::string, std::string>, uint64_t> replaced;

uint64_t replaced_tables()
{
  std::lock_guard<std::mutex> guard(replaced_mutex);
  return replaced_count;
}

void note_replaced_table(const std::string &db, const std::string &table)
{
  std::lock_guard<std::mutex> guard(replaced_mutex);
  replaced[{db, table}]= ++replaced_count;
}

static bool replaced_since(const std::string &db, const std::string &table,
                           uint64_t count)
{
  std::lock_guard<std::mutex> guard(replaced_mutex);
  const auto last= replaced.find({db, table});
  return last != replaced.end() && last->second > count;
}

bool changed_by_others(duckdb::Connection &con, const std::string &db,
                       const std::string &table, bool writes,
                       uint64_t replaced_before)
{
  if (replaced_since(db, table, replaced_before))
    return true;
  bool found= false, changed= false;
  Columns columns;
  con.context->RunFunctionInTransaction([&] {
    const auto entry= find_table(*con.context, db, table);
    if (!entry)
      return;
    found= true;
    changed= entry->HasParent();
    if (changed && !writes)
      columns= columns_of(*entry);
  });
  if (found && (!changed || writes))
    return changed;

  bool exists= false;
  Columns new_columns;
  auto newest= DuckdbManager::CreateConnection();
  if (!newest)
    return true;
  newest->context->RunFunctionInTransaction([&] {
    const auto entry= find_table(*newest->context, db, table);
    exists= entry.get() != nullptr;
    if (exists && found)
      new_columns= columns_of(*entry);
  });
  return exists && (!found || columns != new_columns);
}

} // namespace myduck
