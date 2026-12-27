#define MYSQL_SERVER 1
#include <my_global.h>
#include "sql_class.h"
#include "sql_table.h"
#include "datadict.h"
#include "mariadb_compat.h"
#undef UNKNOWN

#include "duckdb_names.h"

#include <vector>

#include "duckdb.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database_manager.hpp"

namespace myduck
{

bool table_in_server(const std::string &db, const std::string &table)
{
  char path[FN_REFLEN + 1], name[NAME_CHAR_LEN + 1];
  build_table_filename(path, sizeof(path) - 1, db.c_str(), table.c_str(),
                       reg_ext, 0);
  LEX_CSTRING engine= {name, 0};
  const Table_type type= frm_type_compat(dd_frm_type, path, &engine);
  return type != TABLE_TYPE_UNKNOWN && type != TABLE_TYPE_VIEW &&
         (!engine.length ||
          duckdb::StringUtil::CIEquals(std::string(engine.str, engine.length),
                                       "DUCKDB"));
}

static std::vector<std::string> twin_databases(const std::string &db)
{
  std::vector<std::string> twins;
  if (lower_case_table_names)
    return twins;
  MY_DIR *dir= my_dir(mysql_real_data_home, MYF(0));
  if (!dir)
    return twins;
  for (size_t i= 0; i < dir->number_of_files; i++)
  {
    char name[NAME_LEN + 1];
    const size_t length=
        filename_to_tablename(dir->dir_entry[i].name, name, sizeof(name), true);
    const std::string other(name, length);
    if (other != db && duckdb::StringUtil::CIEquals(other, db))
      twins.push_back(other);
  }
  my_dirend(dir);
  return twins;
}

bool lock_twin_names(THD *thd, const std::string &db, const std::string &table)
{
  for (const auto &twin : twin_databases(db))
  {
    MDL_request request;
    MDL_REQUEST_INIT(&request, MDL_key::TABLE, twin.c_str(), table.c_str(),
                     MDL_SHARED, MDL_STATEMENT);
    if (thd->mdl_context.try_acquire_lock(&request) || !request.ticket)
      return false;
  }
  return true;
}

CatalogName find_in_catalog(duckdb::Connection &con, const std::string &db,
                            const std::string &table)
{
  CatalogName found;
  auto &context= *con.context;
  context.RunFunctionInTransaction([&]() {
    auto entry= duckdb::Catalog::GetEntry(
        context,
        duckdb::EntryLookupInfo(
            duckdb::CatalogType::TABLE_ENTRY,
            duckdb::QualifiedName(
                duckdb::DatabaseManager::GetDefaultDatabase(context),
                duckdb::Identifier(db), duckdb::Identifier(table))),
        duckdb::OnEntryNotFound::RETURN_NULL);
    if (!entry || entry->internal)
      return;
    found.taken= true;
    found.view= entry->type == duckdb::CatalogType::VIEW_ENTRY;
    found.db= entry->ParentSchema().name.GetIdentifierName();
    found.table= entry->name.GetIdentifierName();
  });
  found.exact= found.taken && (lower_case_table_names || found.table == table);
  if (!found.exact)
    return found;
  for (const auto &twin : twin_databases(db))
    if (table_in_server(twin, table))
    {
      found.exact= false;
      found.db= twin;
      break;
    }
  return found;
}

} // namespace myduck
