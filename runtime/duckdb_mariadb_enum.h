/*
  Copyright (c) 2026, MariaDB Foundation.
  Copyright (c) 2026, Roman Nozdrin <drrtuy@gmail.com>
  Copyright (c) 2026, Leonid Fedorov <leontodys@gmail.com>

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
#include <string>
#include <vector>

namespace duckdb
{
class ClientContext;
class DatabaseInstance;
class Expression;
class LogicalOperator;
}

namespace myduck
{

/*
  An ENUM or SET column that a query reads, by its names in DuckDB. Without
  names it is one of another engine.
*/
struct EnumColumn
{
  std::string schema;
  std::string table;
  std::string column;
  bool is_set;
  std::vector<std::string> labels;
};
using EnumColumns= std::vector<EnumColumn>;

/*
  DuckDB sorts and compares by lower(strip_accents(column)), one function for
  each part of the collation. Returns the column; with more functions the query
  itself has one of them.
*/
const duckdb::Expression &without_collation(const duckdb::Expression &key);

/* The number in an operand that DuckDB, not the query, converts to text */
const duckdb::Expression *number_as_text(const duckdb::Expression &operand);

struct EnumUse
{
  size_t sort_keys= 0;
  bool as_number= false;
};

/**
  DuckDB has the text of an ENUM or SET, MariaDB sorts by its number. Replaces
  such sort keys in a plan and returns how many there were, and if the query
  needs the number elsewhere.
*/
EnumUse sort_enums_by_number(duckdb::ClientContext &context,
                            duckdb::LogicalOperator &plan,
                            const EnumColumns &columns);

/* Queries that this thread plans meanwhile sort these columns by number */
class SortedEnums
{
public:
  explicit SortedEnums(const EnumColumns &columns);
  ~SortedEnums();
  SortedEnums(const SortedEnums &)= delete;
  SortedEnums &operator=(const SortedEnums &)= delete;
};

/**
  The labels of an ENUM column that an expression in an operator is, if both
  expressions have the same ones; otherwise null
*/
const std::vector<std::string> *
labels_of_both(duckdb::ClientContext &context, const duckdb::Expression &left,
               const duckdb::Expression &right,
               const duckdb::LogicalOperator &op);

void sort_used_enums(duckdb::ClientContext &context,
                     duckdb::LogicalOperator &plan);

void register_mariadb_enum_functions(duckdb::DatabaseInstance &db);

} // namespace myduck
