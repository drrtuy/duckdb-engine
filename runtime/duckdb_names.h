#ifndef DUCKDB_NAMES_H
#define DUCKDB_NAMES_H

#include <my_global.h>
#include <string>

namespace duckdb
{
class Connection;
}

class THD;

namespace myduck
{

struct CatalogName
{
  bool taken= false, exact= false, view= false;
  std::string db, table;
};

bool table_in_server(const std::string &db, const std::string &table);

bool lock_twin_names(THD *thd, const std::string &db, const std::string &table);

CatalogName find_in_catalog(duckdb::Connection &con, const std::string &db,
                            const std::string &table);

} // namespace myduck

#endif
