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

#include <string>

class Item;
class THD;
struct TABLE;
template <class T> class List;

namespace duckdb
{
class DatabaseInstance;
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

struct DuckdbAssignments
{
  std::string set;
  /** Rows that the statement changes */
  std::string changed;
  /** Rows whose new value does not fit into its column; may be empty */
  std::string misfits;
};

/** @return true if MariaDB has to update the rows one by one */
bool build_duckdb_assignments(THD *thd, TABLE *table, List<Item> &fields,
                              List<Item> &values, DuckdbAssignments &result);

void register_text_comparison(duckdb::DatabaseInstance &db);

} // namespace myduck

#endif
