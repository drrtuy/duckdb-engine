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

#include <string>

namespace duckdb
{
class DatabaseInstance;
}

namespace myduck
{

/*
  Error 1690. DuckDB ends the transaction after its own errors of this kind, but
  not after one of a kind that has nothing to do with the data.
*/
[[noreturn]] void throw_out_of_range(const std::string &message);

/* A function: the difference with an UNSIGNED number, an error below 0 */
#define MARIADB_UNSIGNED "mariadb_unsigned"

/**
  MariaDB's operators. MariaDB adds, subtracts and multiplies in BIGINT or
  DOUBLE, DuckDB in the type of the columns: 100 + 100 of a TINYINT was an
  error, and FLOAT lost digits.
  Bit operators work on BIGINT UNSIGNED in MariaDB.
*/
void register_mariadb_integer_functions(duckdb::DatabaseInstance &db);

} // namespace myduck
