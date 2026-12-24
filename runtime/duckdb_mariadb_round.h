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

#include <functional>

namespace duckdb
{
class DatabaseInstance;
class Expression;
}

namespace myduck
{

/*
  Functions for a DOUBLE column and what is made of it: MariaDB takes such a
  number as it is, and rounds halves to even
*/
#define MARIADB_ROUND_REAL "mariadb_round_real"
#define MARIADB_FLOOR_REAL "mariadb_floor_real"
#define MARIADB_CEIL_REAL "mariadb_ceil_real"

/* A function: the text of ROUND(value, digits), 1.00 and not 1 */
#define MARIADB_ROUNDED_TEXT "mariadb_rounded_text"

/*
  Quotients (a, b, div_precision_increment) of integers and DECIMALs. MariaDB
  cuts them after 9, 18, ... digits, and shows a few more than a has.
*/
#define MARIADB_QUOTIENT "mariadb_quotient"             /* a part of a calculation */
#define MARIADB_FULL_QUOTIENT "mariadb_full_quotient"   /* a part of a result */
#define MARIADB_EXACT_QUOTIENT "mariadb_exact_quotient" /* what it shows */

/*
  (number): rounded to the digits that MariaDB shows. It compares, groups and
  returns numbers like that: p/3*3 = p, although p/3 is cut.
*/
#define MARIADB_SHOWN "mariadb_shown"

/* ROUND(number, digits) of a DECIMAL with 128 bits, faster than DuckDB's */
#define MARIADB_ROUND_LONG "mariadb_round_long"

/* TRUNCATE(number, digits) of an integer or DECIMAL that has no quotient */
#define MARIADB_TRUNCATE "mariadb_truncate"

/* (number, digits): the same number as a DECIMAL with that many digits */
#define MARIADB_WITH_SCALE "mariadb_with_scale"

/** After how many digits MariaDB cuts the quotient of two DECIMALs */
int digits_of_quotient(int scale, int divisor_scale, int increment);

/**
  The digits that MariaDB shows of a DECIMAL, Item::decimals. A quotient has
  more, and so has what is calculated from it.
  @param column  the same for a column of the plan; the type is used without
  @return UNKNOWN_DIGITS for a DOUBLE that is not made of quotients
*/
static constexpr int UNKNOWN_DIGITS= 255;
int shown_digits(
    const duckdb::Expression &number,
    const std::function<int(const duckdb::Expression &)> &column= nullptr);

/**
  Rounding of quotients. MariaDB divides and averages integers and DECIMALs
  exactly, DuckDB in DOUBLE: 2.01/2 is a bit less than 1.005 there, and
  ROUND(2.01/2, 2) gives 1.00 instead of 1.01.

  Replaces round(), floor(), ceil() of DOUBLE and the cast from DOUBLE to
  DECIMAL by functions that take a number for the short decimal one it is a
  few units in the last place away from, and sum() and avg() of DOUBLE by the
  ones that do not lose digits.
*/
void register_mariadb_rounding(duckdb::DatabaseInstance &db);

} // namespace myduck
