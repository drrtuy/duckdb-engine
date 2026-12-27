#define MYSQL_SERVER 1
#include <my_global.h>
#include "log.h"

#undef UNKNOWN

#include "duckdb.hpp"
#include "duckdb_macro.h"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/scalar_macro_catalog_entry.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/function/macro_function.hpp"
#include "duckdb/main/database_manager.hpp"

#include <algorithm>
#include <vector>

namespace myduck
{

static void run(duckdb::Connection &con, const std::string &sql)
{
  auto result= con.Query(sql);
  if (result->HasError())
    result->GetErrorObject().Throw();
}

static std::vector<std::string> overloads(duckdb::ClientContext &context,
                                          const duckdb::Identifier &database,
                                          const std::string &name)
{
  auto &entry=
      duckdb::Catalog::GetEntry<duckdb::ScalarMacroCatalogEntry>(
          context, duckdb::QualifiedName(database, duckdb::Identifier("main"),
                                         duckdb::Identifier(name)));
  std::vector<std::string> found;
  for (const auto &macro : entry.macros)
    found.push_back(macro->ToSQL());
  std::sort(found.begin(), found.end());
  return found;
}

static bool is_current(duckdb::Connection &con, const std::string &name,
                       const std::string &definition)
{
  run(con, "CREATE OR REPLACE TEMP MACRO " + name + definition);
  bool same= false;
  con.context->RunFunctionInTransaction([&] {
    same= overloads(*con.context, duckdb::Identifier("temp"), name) ==
          overloads(*con.context,
                    duckdb::DatabaseManager::GetDefaultDatabase(*con.context),
                    name);
  });
  run(con, "DROP MACRO temp.main." + name);
  return same;
}

struct ColumnDefault
{
  std::string column, expression;
};

static std::vector<ColumnDefault> defaults_with(duckdb::Connection &con,
                                                const std::string &name)
{
  std::vector<ColumnDefault> found;
  auto result= con.Query(
      "SELECT schema_name, table_name, column_name, column_default "
      "FROM duckdb_columns() WHERE database_name = current_database() AND "
      "NOT internal AND NOT is_generated AND contains(lower(column_default), '" + name + "')");
  if (result->HasError())
    result->GetErrorObject().Throw();
  auto quoted= [](const duckdb::Value &value) {
    return duckdb::SQLQuotedIdentifier::ToString(value.ToString());
  };
  for (auto chunk= result->Fetch(); chunk && chunk->size();
       chunk= result->Fetch())
    for (duckdb::idx_t i= 0; i < chunk->size(); i++)
      found.push_back({"ALTER TABLE " + quoted(chunk->GetValue(0, i)) + "." +
                           quoted(chunk->GetValue(1, i)) + " ALTER COLUMN " +
                           quoted(chunk->GetValue(2, i)),
                       chunk->GetValue(3, i).ToString()});
  return found;
}

void create_macro(duckdb::Connection &con, const std::string &name,
                  const std::string &definition)
{
  const std::string create= "CREATE OR REPLACE MACRO " + name + definition;
  auto created= con.Query(create);
  if (!created->HasError())
    return;
  if (created->GetErrorObject().Type() != duckdb::ExceptionType::DEPENDENCY)
    created->GetErrorObject().Throw();
  if (is_current(con, name, definition))
    return;

  run(con, "BEGIN");
  try
  {
    const auto defaults= defaults_with(con, name);
    for (const auto &item : defaults)
      run(con, item.column + " DROP DEFAULT");
    run(con, create);
    for (const auto &item : defaults)
      run(con, item.column + " SET DEFAULT " + item.expression);
    run(con, "COMMIT");
  }
  catch (const std::exception &e)
  {
    con.Query("ROLLBACK");
    sql_print_warning("DuckDB: function %s() keeps its earlier definition in "
                      "all queries, because something in the database depends "
                      "on it: %s; %s",
                      name.c_str(), created->GetError().c_str(),
                      duckdb::ErrorData(e).Message().c_str());
  }
}

} // namespace myduck
