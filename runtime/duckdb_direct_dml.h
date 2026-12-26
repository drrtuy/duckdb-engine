/*
  Copyright (c) 2026, MariaDB Foundation.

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

/*
  UPDATE and DELETE that DuckDB runs as one statement. The statement is built
  from the items of MariaDB, never from the text of the query, and only from
  conditions and values that give the same result in both.
*/

#ifndef DUCKDB_DIRECT_DML_H
#define DUCKDB_DIRECT_DML_H

#include <cstdint>
#include <string>
#include <vector>

class Item;
class THD;
struct TABLE;
template <class T> class List;

namespace duckdb
{
class ClientContext;
class DatabaseInstance;
struct LogicalType;
}

namespace myduck
{

struct DuckdbCondition
{
  /** Empty if no part of the condition has a counterpart in DuckDB */
  std::string sql;
  /** Not exact: DuckDB keeps rows that MariaDB still has to check */
  bool exact= true;
};

/** @param key_has_weights  see ha_duckdb::key_has_weights() */
DuckdbCondition build_duckdb_condition(THD *thd, TABLE *table,
                                       Item *condition, bool key_has_weights);

/** The column of the query that has the new value of this number */
inline std::string dml_value_name(size_t number)
{
  return "#mdb_v" + std::to_string(number);
}

class CountTextChanges
{
  duckdb::ClientContext &context;

public:
  explicit CountTextChanges(duckdb::ClientContext &context);
  ~CountTextChanges();
  uint64_t changes(uint64_t found, bool &retry) const;
};

struct DuckdbAssignments
{
  std::string set;
  /**
    The same for an UPDATE of all matching rows, which counts the changes and
    notes misfits itself, see MARIADB_CHANGE
  */
  std::string counting_set;
  bool changes_every_row= false;
  bool constant_text= false;
  /** The same if MARIADB_STORE can do all of it: one column, or empty */
  std::string storing_set;
  /**
    The same for several columns, or empty. A row that changes counts once for
    each of them, which only a single row allows.
  */
  std::string one_row_set;
  /** Rows that the statement changes */
  std::string changed;
  /** Rows whose new value does not fit into its column; may be empty */
  std::string misfits;
  /** Whether some value is calculated from the columns of the row */
  bool reads_row= false;
  /** For * REPLACE (): the new values in place of the old ones */
  std::string replaced;
  /** Rows, with the new values, that violate a CHECK; may be empty */
  std::string violations;
  /**
    For each value whether a query of the rows has to calculate it, see
    prepare_dml_query(). It is in the column with this number.
  */
  std::vector<bool> is_asked;
};

/**
  @param can_ask  whether a query can calculate the values that have no
                  counterpart in DuckDB
  @param types    those of the values that it calculates, once they are known
  @return true if MariaDB has to update the rows one by one
*/
bool build_duckdb_assignments(THD *thd, TABLE *table, List<Item> &fields,
                              List<Item> &values, bool can_ask,
                              const std::vector<duckdb::LogicalType> *types,
                              DuckdbAssignments &result);

void register_text_comparison(duckdb::DatabaseInstance &db);

} // namespace myduck

#endif
