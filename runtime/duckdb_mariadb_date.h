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

/* A function: the date or time, or NULL if MariaDB does not have the year */
#define MARIADB_DATE_IN_RANGE "mariadb_date_in_range"

/**
  DATE_FORMAT(), and the type of DATE plus an interval: a DATE again if the
  interval has days, months or years, as in MariaDB.
*/
void register_mariadb_date_functions(duckdb::DatabaseInstance &db);

} // namespace myduck
