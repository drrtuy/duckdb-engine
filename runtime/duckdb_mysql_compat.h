/*
  Copyright (c) 2026, MariaDB Foundation.

  This program is free software; you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation; version 2 of the License.
*/

#pragma once

#include <string>
#include <cstdint>

namespace duckdb
{
class DatabaseInstance;
}

namespace myduck
{

/**
  Register DuckDB scalar function overloads for MariaDB compatibility.
  Called once during DuckdbManager::Initialize().
*/
void register_mariadb_compat_functions(duckdb::DatabaseInstance &db);

/*
  The week number for %U %u %V %v and the year for %X %x of DATE_FORMAT(),
  calculated as MariaDB does
*/
uint32_t mariadb_format_week(uint32_t year, uint32_t month, uint32_t day,
                             char specifier, uint32_t *week_year);

} /* namespace myduck */
