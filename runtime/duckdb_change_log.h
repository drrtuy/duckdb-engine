#ifndef DUCKDB_CHANGE_LOG_H
#define DUCKDB_CHANGE_LOG_H

#include <my_global.h>
#include <algorithm>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace duckdb
{
class Connection;
}

namespace myduck
{

struct TableRename
{
  std::string db, from, to;
};

struct DdlStatement
{
  enum State
  {
    NONE,
    OPEN,
    COMMITTED,
    FAILED
  };
  ulonglong query_id= 0;
  ulonglong log_id= 0;
  State state= NONE;
  uint next_pair= 0;
  bool finished= false, postpones_drops= false;
  std::vector<TableRename> calls, uncommitted;
  std::vector<ulonglong> logs;
  std::map<std::pair<std::string, std::string>, std::string> missing_key_indexes;

  void keep_log()
  {
    if (std::find(logs.begin(), logs.end(), log_id) == logs.end())
      logs.push_back(log_id);
  }

  bool replaces(const std::string &db, const std::string &table) const
  {
    return std::any_of(calls.begin(), calls.end(),
                       [&](const TableRename &call) {
                         return call.db == db && call.from == table;
                       });
  }
};

std::string change_log_write_query(ulonglong id,
                                   const std::vector<TableRename> &renames,
                                   bool done);

std::string change_log_drop_query(ulonglong id);

std::vector<std::string> change_log_tables(duckdb::Connection &con);

std::string change_log_table(ulonglong id);

ulonglong next_change_log_id();

bool change_log_find(duckdb::Connection &con, const std::string &log_table,
                     const TableRename &rename, bool done, std::string *seq);

std::vector<TableRename>
change_log_unfinished_drops(duckdb::Connection &con,
                            const std::string &log_table);

struct CatalogName
{
  bool taken= false, exact= false;
  std::string db, table;
};

/** A table whose engine cannot be read counts as a DuckDB table */
bool table_in_server(const std::string &db, const std::string &table);

/** Whether MariaDB has a database whose name differs only in case */
bool has_twin_database(const std::string &db);

CatalogName find_in_catalog(duckdb::Connection &con, const std::string &db,
                            const std::string &table);

} // namespace myduck

#endif
