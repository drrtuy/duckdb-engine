#define MYSQL_SERVER 1
#include <my_global.h>
#include "log.h"

#undef UNKNOWN

#include "duckdb.hpp"
#include "duckdb_macro.h"
#include "duckdb/parser/keyword_helper.hpp"

#include <vector>

namespace myduck
{

static void run(duckdb::Connection &con, const std::string &sql)
{
  auto result= con.Query(sql);
  if (result->HasError())
    result->GetErrorObject().Throw();
}

static std::string stored_definition(duckdb::Connection &con,
                                     const std::string &name,
                                     const std::string &database)
{
  auto result= con.Query(
      "SELECT string_agg(parameters::VARCHAR || macro_definition, ';' "
      "ORDER BY len(parameters)) FROM duckdb_functions() "
      "WHERE function_type = 'macro' AND NOT internal AND function_name = '" +
      name + "' AND database_name = " + database);
  if (result->HasError())
    result->GetErrorObject().Throw();
  auto chunk= result->Fetch();
  return chunk && chunk->size() ? chunk->GetValue(0, 0).ToString() : "";
}

static bool is_current(duckdb::Connection &con, const std::string &name,
                       const std::string &definition)
{
  run(con, "CREATE OR REPLACE TEMP MACRO " + name + definition);
  const bool same= stored_definition(con, name, "'temp'") ==
                   stored_definition(con, name, "current_database()");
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
    return duckdb::KeywordHelper::WriteQuoted(value.ToString(), '"');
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
