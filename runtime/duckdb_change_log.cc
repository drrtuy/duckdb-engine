#include <my_global.h>
#include "sql_class.h"
#include "sql_table.h"
#undef UNKNOWN

#include "duckdb_change_log.h"

#include <atomic>

#include "duckdb.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/main/client_context.hpp"

#include "duckdb_foreign_key.h"
#include "duckdb_query.h"
#include "duckdb_types.h"

namespace myduck
{

static const std::string CHANGE_LOG_PREFIX= "mdb_change_log_";
static const size_t CHANGE_LOG_DIGITS= 60;

static std::string literal(const std::string &str)
{
  return duckdb_string_literal(str.data(), str.size());
}

static std::string same_rename(const TableRename &rename)
{
  const std::string fold= lower_case_table_names ? "lower" : "";
  return "(" + fold + "(db), " + fold + "(old_name), " + fold +
         "(new_name)) = (" + fold + "(" + literal(rename.db) + "), " + fold +
         "(" + literal(rename.from) + "), " + fold + "(" +
         literal(rename.to) + "))";
}

static std::vector<std::string> fetch_column(duckdb::Connection &con,
                                             const std::string &query)
{
  std::vector<std::string> values;
  auto result= duckdb_query(con, query);
  if (result->HasError())
    result->ThrowError();
  while (auto chunk= result->Fetch())
  {
    if (!chunk->size())
      break;
    for (duckdb::idx_t row= 0; row < chunk->size(); row++)
      if (!chunk->GetValue(0, row).IsNull())
        values.push_back(chunk->GetValue(0, row).ToString());
  }
  return values;
}

ulonglong next_change_log_id()
{
  static std::atomic<ulonglong> last{my_hrtime().val};
  return ++last;
}

std::string change_log_table(ulonglong id)
{
  const std::string digits= std::to_string(id);
  return "\"main\"." +
         quote_duckdb_identifier(
             CHANGE_LOG_PREFIX +
             std::string(CHANGE_LOG_DIGITS - digits.size(), '0') + digits);
}

std::string change_log_write_query(ulonglong id,
                                   const std::vector<TableRename> &renames,
                                   bool done)
{
  const std::string table= change_log_table(id);
  std::string query= "CREATE TABLE IF NOT EXISTS " + table +
                     "(seq BIGINT, db VARCHAR, old_name VARCHAR, "
                     "new_name VARCHAR, done BOOLEAN);";
  for (const auto &rename : renames)
  {
    const std::string names= literal(rename.db) + "," + literal(rename.from) +
                             "," + literal(rename.to);
    query+= "DELETE FROM " + table + " WHERE NOT done AND " +
            same_rename(rename) + ";";
    query+= "INSERT INTO " + table + " SELECT coalesce(max(seq), 0) + 1," +
            names + (done ? ",true" : ",false") + " FROM " + table + ";";
  }
  return query;
}

std::string change_log_drop_query(ulonglong id)
{
  return "DROP TABLE IF EXISTS " + change_log_table(id);
}

std::vector<std::string> change_log_tables(duckdb::Connection &con)
{
  std::vector<std::string> tables= fetch_column(
      con, "SELECT table_name FROM duckdb_tables() WHERE database_name = "
           "current_database() AND schema_name = 'main' AND "
           "regexp_full_match(table_name, '" +
               CHANGE_LOG_PREFIX + "[0-9]{" +
               std::to_string(CHANGE_LOG_DIGITS) + "}')");
  for (auto &table : tables)
    table= "\"main\"." + quote_duckdb_identifier(table);
  return tables;
}

bool change_log_find(duckdb::Connection &con, const std::string &log_table,
                     const TableRename &rename, bool done, std::string *seq)
{
  auto found= fetch_column(
      con, "SELECT max(seq) FROM " + log_table + " WHERE done = " +
               (done ? "true" : "false") +
               " AND " + same_rename(rename));
  if (found.empty())
    return false;
  *seq= found[0];
  return true;
}

std::vector<TableRename>
change_log_unfinished_drops(duckdb::Connection &con,
                            const std::string &log_table)
{
  const std::string rows=
      " FROM " + log_table + " WHERE NOT done AND new_name = '' ORDER BY seq";
  const auto dbs= fetch_column(con, "SELECT db" + rows);
  const auto tables= fetch_column(con, "SELECT old_name" + rows);
  std::vector<TableRename> drops;
  for (size_t i= 0; i < dbs.size() && i < tables.size(); i++)
    drops.push_back({dbs[i], tables[i], ""});
  return drops;
}

bool table_in_server(const std::string &db, const std::string &table)
{
  char path[FN_REFLEN + 1];
  build_table_filename(path, sizeof(path) - 1, db.c_str(), table.c_str(),
                       reg_ext, 0);
  return !access(path, F_OK);
}

CatalogName find_in_catalog(duckdb::Connection &con, const std::string &db,
                            const std::string &table)
{
  CatalogName found;
  auto &context= *con.context;
  context.RunFunctionInTransaction([&]() {
    auto entry= duckdb::Catalog::GetEntry<duckdb::TableCatalogEntry>(
        context,
        duckdb::QualifiedName(duckdb::Identifier::InvalidCatalog(),
                              duckdb::Identifier(db),
                              duckdb::Identifier(table)),
        duckdb::OnEntryNotFound::RETURN_NULL);
    if (!entry)
      return;
    found.taken= true;
    found.db= entry->ParentSchema().name.GetIdentifierName();
    found.table= entry->name.GetIdentifierName();
  });
  if (found.taken)
    found.exact= lower_case_table_names ||
                 (found.table == table &&
                  (found.db == db || !table_in_server(found.db, found.table)));
  return found;
}

} // namespace myduck
