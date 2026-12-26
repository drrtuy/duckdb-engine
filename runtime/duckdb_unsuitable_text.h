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
#include "duckdb_plan_bounds.h"

#pragma once

#include <string>
#include <vector>

namespace duckdb
{
class Expression;
class LogicalOperator;
}

namespace myduck
{

/* A function: whether MariaDB reads another date or time from a text */
#define MARIADB_OTHER_TIME "mariadb_other_time"

/* A function: whether DuckDB writes bytes as \\x00 when it makes text of them */
#define MARIADB_OTHER_BYTES "mariadb_other_bytes"

/** A CAST of text that is no constant to a DATE, DATETIME or TIME */
bool is_text_as_time(const duckdb::Expression &expression);

const duckdb::Expression *date_in_text(const duckdb::Expression &expression);

/**
  DuckDB reads a date from text as MariaDB does if it is a whole date, and makes
  text of bytes if they are ASCII. The queries tell whether a table has others.
  @param[out] queries  they find a row if DuckDB must not run the statement
  @return false if this cannot be told
*/
bool find_unsuitable_text(duckdb::LogicalOperator &plan,
                       std::vector<std::string> &queries);

} // namespace myduck
