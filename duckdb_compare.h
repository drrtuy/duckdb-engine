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

#ifndef DUCKDB_COMPARE_H
#define DUCKDB_COMPARE_H

#include <set>
#include <string>

class Item;
class Item_func;
class st_select_lex;
class Field_enum;
struct st_typelib;

struct Duckdb_datetime_texts
{
  std::set<std::string> against_dates;
  std::set<std::string> elsewhere;
};

class Duckdb_datetime_collection
{
public:
  explicit Duckdb_datetime_collection(Duckdb_datetime_texts *texts);
  ~Duckdb_datetime_collection();
};

class Duckdb_collation_check
{
public:
  explicit Duckdb_collation_check(bool joins_engines);
  ~Duckdb_collation_check();
};

bool duckdb_compares_differently(Item_func *function);
bool duckdb_condition_differs(Item *condition);
bool duckdb_sorts_differently(Item *item);
bool duckdb_extremes_differ(Item *item);
bool duckdb_subquery_compares_differently(st_select_lex *select);
const st_typelib *duckdb_enum_labels(const Field_enum *field);

#endif
