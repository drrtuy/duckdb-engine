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

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

#include "duckdb.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/query_result_stream.hpp"

class THD;

#include "duckdb_mariadb_enum.h"
#include "duckdb_plan_bounds.h"
#include "mariadb_names.h"

namespace myduck
{

using DuckdbChunkStream= duckdb::QueryResultStream<duckdb::ChunkFormat>;

enum class SqlRegionType
{
  NONE,
  COMMENT,
  QUOTED,
  UNTERMINATED
};

SqlRegionType scan_sql_region(const std::string &sql, size_t start,
                              bool backslash_escapes, size_t &end);

bool mariadb_query_has_lexical_mismatch(THD *thd, const char *query,
                                        size_t length,
                                        bool standard_strings= false);

/*
  Blocking: runs the query to completion and returns the retained
  (materialized) result. For DML, DDL and metadata queries.
*/
duckdb::unique_ptr<duckdb::QueryResult>
duckdb_query(duckdb::Connection &connection, const std::string &query);

/**
  The COMMIT statement without its parser and planner, for no other session can
  commit meanwhile. It runs in this thread.
  @return true on error
*/
bool commit_transaction(duckdb::Connection &connection, std::string &error);

/*
  Submits the query and opens a chunk stream on it, so rows are produced
  on demand and the result is never materialized. On failure returns
  nullptr and sets @p error.
*/
duckdb::unique_ptr<DuckdbChunkStream>
duckdb_stream_mariadb_query(duckdb::Connection &connection, const std::string &query,
                            std::string &error);

duckdb::unique_ptr<duckdb::QueryResult>
duckdb_query(THD *thd, const std::string &query, bool need_config= true);

/** What is known of a query after it was bound */
struct BoundQuery
{
  duckdb::vector<duckdb::LogicalType> types;
  DecimalPlan decimals;
};

/**
  @param changed_rows  set if the query finds the rows of an UPDATE or DELETE,
                       where no warning of MariaDB may be lost
*/
bool duckdb_can_bind(THD *thd, const std::string &query,
                     duckdb::unique_ptr<duckdb::SQLStatement> &statement,
                     const StatementNames &names, const EnumColumns &enums,
                     size_t enum_sort_keys, std::string &error,
                     BoundQuery *changed_rows, bool has_external_tables);

/** Whether DuckDB can bind another statement made of the parts of such a query */
bool duckdb_can_bind(THD *thd, const duckdb::SQLStatement &statement);

/** The next statement to run is this one and has these DECIMALs */
void use_decimals(const duckdb::SQLStatement &statement,
                  const DecimalPlan &decimals);

bool bind_statement_parameters(duckdb::QueryNode &node,
                               duckdb::SQLStatement &statement,
                               const std::vector<duckdb::Value> &parameters);

/*
  Also opens the THD's interruptible window (DuckdbThdContext::
  begin_interruptible()); the caller closes it with end_interruptible()
  once the stream is released.
*/
duckdb::unique_ptr<DuckdbChunkStream>
duckdb_stream_mariadb_query(THD *thd, const std::string &query, std::string &error,
                            bool need_config= true);

duckdb::unique_ptr<DuckdbChunkStream>
duckdb_stream_mariadb_query(THD *thd, const std::string &query, std::string &error,
                            bool need_config,
                            duckdb::unique_ptr<duckdb::SQLStatement> statement);

duckdb::unique_ptr<duckdb::QueryResult>
duckdb_query(const std::string &query);

/*
  Runs SQL the engine built itself (already quoted for DuckDB, so it is not
  rewritten) to completion on a fresh connection. KILL QUERY and
  max_statement_time interrupt it, through the THD's interruptible window.
*/
duckdb::unique_ptr<duckdb::QueryResult>
duckdb_query_interruptible(THD *thd, const std::string &sql);

} // namespace myduck
