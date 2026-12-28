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

#include "duckdb/common/unique_ptr.hpp"

#include <cstdint>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace duckdb
{
class ClientContext;
class DatabaseInstance;
class SelectStatement;
class SQLStatement;
}

namespace myduck
{

struct ResultShape
{
  std::vector<std::vector<std::pair<std::string, std::string>>> selects;
  uint64_t recursion_steps= 0;
};

bool compare_dates_with_datetimes(duckdb::SQLStatement &statement,
                                  const std::set<std::string> &texts);

std::string shape_mariadb_result(duckdb::SelectStatement &statement,
                                 const ResultShape &shape);

duckdb::unique_ptr<duckdb::SQLStatement>
count_rows_statement(const duckdb::SQLStatement &statement);

void register_result_shape_functions(duckdb::DatabaseInstance &db);

bool take_recursion_limit_reached(duckdb::ClientContext &context);

}
