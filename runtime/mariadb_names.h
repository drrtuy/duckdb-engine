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

#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace duckdb
{
class SelectStatement;
}

namespace myduck
{

struct StatementNames
{
  std::vector<std::vector<std::pair<std::string, std::string>>> selects;
  std::map<std::string, std::unique_ptr<std::string>> session_values;
  /** Every GREATEST() and LEAST() of the statement compares only texts */
  bool has_text_extremes= false;
  /** Every SUM() and AVG() adds texts */
  bool sums_only_texts= false;
  /** IFNULL(), COALESCE() and IF() with a text constant choose dates or texts */
  bool shows_dates_or_texts= false;
};

std::string resolve_mariadb_names(duckdb::SelectStatement &statement,
                                  const StatementNames &names);

} // namespace myduck
