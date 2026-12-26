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

#include <cstdint>
#include <string>

namespace duckdb
{
class ClientContext;
class DatabaseInstance;
class SelectStatement;
}

namespace myduck
{

#define MARIADB_DIVISION_BY_ZERO "Division by 0"
#define MARIADB_DATE_OVERFLOW "Datetime function: datetime field overflow"

struct StatementChecks
{
  bool division= false;
  bool dates= false;
  bool changed_before= false;
  uint64_t recursive_steps= 0;
  /** An UPDATE or DELETE: note a warning instead, see take_noted_warning() */
  bool notes= false;
};

std::string check_mariadb_statement(duckdb::SelectStatement &statement,
                                    const StatementChecks &checks);

bool take_recursion_limit_reached(duckdb::ClientContext &context);

/**
  Whether MariaDB would have given a warning or an error for a value that was
  calculated since the last call
*/
bool take_noted_warning(duckdb::ClientContext &context);
void note_warning(duckdb::ClientContext &context);

#define MARIADB_NOTED_NULL "mariadb_noted_null"

/**
  (new value, whether the row changes, whether MariaDB would refuse the value or
  store another one): returns the value, counts the changes and notes a warning
*/
#define MARIADB_CHANGE "mariadb_change"
/**
  (changes, misfits) in the condition of an UPDATE: whether the row gets its new
  values. Counts the rows and the changes, and notes a value that does not fit.
*/
#define MARIADB_TAKES "mariadb_takes"
/**
  (column, number or value of its type[, limit]): the value as the column stores
  it. Counts the rows and the changes. A number out of the range of the column is
  noted, and the row keeps its old value. The limit is the number of characters
  of a text, or of what microseconds a time has to be a multiple. With a limit
  below 0 a NULL is noted, too.
*/
#define MARIADB_STORE "mariadb_store"
/** The bytes of a text or BLOB */
#define MARIADB_BYTES "mariadb_bytes"
/** (a, b) of one type: whether they differ, by the bytes of a text */
#define MARIADB_DIFFERS "mariadb_differs"
uint64_t take_counted_changes(duckdb::ClientContext &context);
/** The rows that MARIADB_TAKES or MARIADB_STORE has seen */
uint64_t take_counted_rows(duckdb::ClientContext &context);

void register_mariadb_checks(duckdb::DatabaseInstance &db);

} // namespace myduck
