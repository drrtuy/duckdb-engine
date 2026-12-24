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

#include "duckdb/common/unique_ptr.hpp"

#include <string>

namespace duckdb
{
class SelectStatement;
class SQLStatement;
}

namespace myduck
{

/* (time): a TIMESTAMP as the local time of the session, others as they are */
#define MARIADB_LOCAL_TIME "mariadb_local_time"

/* Function names that MARIADB_LOWER etc. get in a parsed statement */
#define MARIADB_LOWER "mariadb_lower"
#define MARIADB_UPPER "mariadb_upper"

/*
  GROUP_CONCAT(DISTINCT text): an aggregate of the text, the separator and the
  text again, which becomes its sort key in the plan
*/
#define MARIADB_CONCAT_DISTINCT "mariadb_concat_distinct"

/**
  Changes a parsed statement where DuckDB would calculate in another way and
  the plan is too late to tell:

  - a / b becomes a quotient with the digits that MariaDB calculates, and
    AVG(x) the quotient of SUM(x) and COUNT(x). In the select list it is a
    DECIMAL with all the digits of the result, otherwise a DOUBLE;
  - LOWER() and UPPER() get names of their own, because DuckDB uses lower()
    for collations;
  - WITH ROLLUP without ORDER BY gets the order of MariaDB, where the totals
    come after their groups.

  - a <=> b is IS NOT DISTINCT FROM, and a || b is CONCAT(a, b) if
    PIPES_AS_CONCAT is set;
  - (a, b) = (x, y), <>, <, IN and NOT IN with rows of columns and constants
    become comparisons of the parts, with the same result for NULL;
  - GREATEST() and LEAST() of texts become comparisons, which know collations.

  @param merges_derived  derived_merge of optimizer_switch
  @param pipes_as_concat  sql_mode has PIPES_AS_CONCAT
  @param has_text_extremes  every GREATEST() and LEAST() compares only texts
  @return why MariaDB has to run the statement, or an empty text
*/
std::string adapt_mariadb_statement(duckdb::SelectStatement &statement,
                                    unsigned div_precision_increment,
                                    bool merges_derived,
                                    bool pipes_as_concat= false,
                                    bool has_text_extremes= false);

/*
  SELECT COUNT(*) of the rows that a SELECT has without its LIMIT and OFFSET,
  or nullptr if it is another statement
*/
duckdb::unique_ptr<duckdb::SQLStatement>
count_without_limit(const duckdb::SQLStatement &statement);

} // namespace myduck
