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

#ifndef HA_DUCKDB_PUSHDOWN_H
#define HA_DUCKDB_PUSHDOWN_H

#include "my_global.h"
#include "sql_class.h"
#include "select_handler.h"

#undef UNKNOWN

#include "duckdb.hpp"
#include "duckdb_query.h"
#include "duckdb_mariadb_collation.h"
#include "mariadb_statement.h"

#include <functional>
#include <vector>
#include <string>

extern handlerton *duckdb_hton;

namespace myduck
{
class DuckdbThdContext;
}

/**
  select_handler implementation for DuckDB.

  Pushes SELECT queries down to the DuckDB engine.  Supports both
  pure-DuckDB queries and cross-engine joins where some tables belong
  to other engines (e.g. InnoDB).  External tables are exposed to
  DuckDB via the _mdb_scan table function and replacement scan.
*/
class ha_duckdb_select_handler : public select_handler
{
public:
  ha_duckdb_select_handler(THD *thd_arg, SELECT_LEX *sel_lex,
                           SELECT_LEX_UNIT *sel_unit, std::string &&query);
  ha_duckdb_select_handler(THD *thd_arg, SELECT_LEX_UNIT *sel_unit,
                           std::string &&query);
  ~ha_duckdb_select_handler() override;

  void set_user_variable_statement(duckdb::unique_ptr<duckdb::SQLStatement> statement);
  void sort_by_number(myduck::EnumColumns &&columns) { enums= std::move(columns); }
  void set_cross_engine(std::vector<std::string> &&tables);
  size_t external_table_count() const;

  /* The text of DuckDB's error is reported already */
  void print_error(int error, myf errflag) override
  {
    if (!thd->is_error())
      select_handler::print_error(error, errflag);
  }

protected:
  int init_scan() override;
  int next_row() override;
  int end_scan() override;

private:
  void end_interruptible();
  duckdb::unique_ptr<myduck::DuckdbChunkStream>
  open_stream(std::string &error,
              duckdb::unique_ptr<duckdb::SQLStatement> statement);
  bool count_found_rows();

  /** Set while the query may be interrupted by KILL / max_statement_time */
  myduck::DuckdbThdContext *interruptible_ctx= nullptr;
  std::unique_ptr<myduck::DuckdbChunkStream> query_stream;
  duckdb::unique_ptr<duckdb::SQLStatement> user_variable_statement;
  /* For FOUND_ROWS(), if the statement has an OFFSET */
  duckdb::unique_ptr<duckdb::SQLStatement> count_statement;
  myduck::EnumColumns enums;
  std::unique_ptr<duckdb::DataChunk> current_chunk;
  size_t current_row_index;
  ha_rows returned_rows= 0;

  StringBuffer<4096> query_string;

  /** true when the query mixes DuckDB and non-DuckDB tables */
  bool has_cross_engine= false;

  /** Names of external tables registered for the current query */
  std::vector<std::string> external_table_names;
};

/**
  Factory function registered in hton->create_select.
  Returns a new ha_duckdb_select_handler if the query can be pushed
  down to DuckDB — either all tables are DuckDB, or at least one is
  DuckDB and the rest can be scanned via the cross-engine mechanism.
*/
select_handler *create_duckdb_select_handler(THD *thd, SELECT_LEX *sel_lex,
                                             SELECT_LEX_UNIT *sel_unit);

/**
  Factory function registered in hton->create_unit.
  Handles UNION/EXCEPT/INTERSECT queries pushed down to DuckDB.
*/
select_handler *create_duckdb_unit_handler(THD *thd,
                                           SELECT_LEX_UNIT *sel_unit);

/** Finds the rows of an UPDATE or DELETE, and the new values, as a SELECT does */
struct DmlQuery
{
  std::unique_ptr<myduck::ChangeOfRows> rows;
  /** Of the values that are asked for */
  myduck::BoundQuery bound;
  myduck::EnumColumns enums;
};

/**
  @param condition  what the optimizer has made of it
  @param values     the new values that the query has to calculate
  @param is_asked   for each value of the statement, whether it is one of them
  @return true if DuckDB cannot give the same rows and values as MariaDB
*/
bool prepare_dml_query(THD *thd, const TABLE *table, Item *condition,
                       List<Item> &values, const std::vector<bool> &is_asked,
                       DmlQuery &query);

/**
  Run a statement made of the rows, with the rules of MariaDB.
  @param has_warnings  MariaDB would have given a warning or an error
  @return true if there is an @p error, which is not reported
*/
bool run_dml_statement(
    THD *thd, const DmlQuery &query,
    duckdb::unique_ptr<duckdb::SQLStatement> statement,
    const std::function<void(duckdb::DataChunk &)> &use_chunk,
    bool &has_warnings, std::string &error);

bool get_statement_parameters(THD *thd, std::vector<duckdb::Value> &values);

#endif /* HA_DUCKDB_PUSHDOWN_H */
