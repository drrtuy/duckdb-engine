/*
  Copyright (c) 2026, MariaDB Foundation.
  Copyright (c) 2026, Roman Nozdrin <drrtuy@gmail.com>
  Copyright (c) 2026, Leonid Fedorov.

  This program is free software; you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation; version 2 of the License.

  This program is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
  GNU General Public License for more details.

  You should have received a copy of the GNU General Public License
  along with this program; if not, write to the Free Software
  Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1335 USA
*/

#pragma once

#include "duckdb/common/types.hpp"
#include "duckdb/function/replacement_scan.hpp"

#include <string>
#include <vector>

struct TABLE;
class THD;

namespace duckdb
{
class DatabaseInstance;
}

namespace myduck
{

/**
  Thread-local registry of external tables available for the current query.
  Set before Connection::Query(), cleared after the query completes.
  The replacement scan callback reads this to decide which tables to redirect
  to the _mdb_scan table function.
*/
std::string external_table_key(const std::string &db, const std::string &name);
void set_external_default_db(const std::string &db);
void register_external_table(TABLE *table, const std::string &where_sql,
                             bool read_by_session,
                             const std::vector<std::string> &filtered,
                             const std::vector<Item *> &session_conditions,
                             const std::string &use);
void clear_external_tables();

/**
  DuckDB replacement scan callback.
  When DuckDB cannot find a table in its catalog, this callback checks the
  thread-local registry.  If the table is registered, it returns a
  TableFunctionRef pointing to _mdb_scan('db.table').
*/
duckdb::unique_ptr<duckdb::TableRef> mariadb_replacement_scan(
    duckdb::ClientContext &context, duckdb::ReplacementScanInput &input,
    duckdb::optional_ptr<duckdb::ReplacementScanData> data);

/**
  Register the _mdb_scan table function and the replacement scan callback
  with the DuckDB instance.  Called once during DuckdbManager::Initialize().
*/
void register_cross_engine_scan(duckdb::DatabaseInstance &db);

} /* namespace myduck */
