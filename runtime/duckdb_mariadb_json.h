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

namespace duckdb
{
class DatabaseInstance;
}

namespace myduck
{

/*
  JSON_VALUE(), JSON_EXTRACT() and JSON_EXISTS() with one constant path to one
  value. DuckDB's own functions write 1.5 for 1.50 and [1,2] for [1, 2], and
  stop the statement at a text that is no JSON.
*/
#define MARIADB_JSON_VALUE "mariadb_json_value"
#define MARIADB_JSON_EXTRACT "mariadb_json_extract"
#define MARIADB_JSON_EXISTS "mariadb_json_exists"

#define MARIADB_JSON_VALID "mariadb_json_valid"
#define MARIADB_JSON_TYPE "mariadb_json_type"

/* JSON_EXTRACT() as an operand of a comparison with text or a number */
#define MARIADB_JSON_TEXT "mariadb_json_text"
#define MARIADB_JSON_NUMBER "mariadb_json_number"

void register_mariadb_json_functions(duckdb::DatabaseInstance &db);

} // namespace myduck
