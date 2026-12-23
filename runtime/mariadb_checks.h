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
};

std::string check_mariadb_statement(duckdb::SelectStatement &statement,
                                    const StatementChecks &checks);

bool take_recursion_limit_reached(duckdb::ClientContext &context);

void register_mariadb_checks(duckdb::DatabaseInstance &db);

} // namespace myduck
