/*
  Copyright (c) 2026, MariaDB Foundation.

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

/* Names and table options of Iceberg lake tables; see duckdb_lake.h. */

#include "duckdb_lake.h"
#include "duckdb_types.h"

#include <my_global.h>
#include "sql_class.h"
#include "table.h"

namespace myduck
{

bool lake_compiled_in()
{
#ifdef DUCKDB_WITH_LAKE
  return true;
#else
  return false;
#endif
}

bool lake_name_valid(const std::string &name)
{
  if (name.empty() || name.size() > 48)
    return false;
  for (unsigned char c : name)
    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
          (c >= '0' && c <= '9') || c == '_'))
      return false;
  return true;
}

std::string lake_alias(const std::string &catalog)
{
  return "__lake_" + catalog;
}

static inline bool set_option(const char *opt)
{
  return opt && *opt;
}

bool lake_target(const TABLE_SHARE *share, LakeTarget &out)
{
  const ha_table_option_struct *o= share ? share->option_struct : nullptr;
  if (!o || !set_option(o->lake_catalog))
    return false;
  out.catalog= o->lake_catalog;
  out.schema= o->lake_schema ? o->lake_schema : "";
  out.table= o->lake_table ? o->lake_table : "";
  return true;
}

std::string lake_qualified(const LakeTarget &t)
{
  return quote_duckdb_identifier(lake_alias(t.catalog)) + "." +
         quote_duckdb_identifier(t.schema) + "." +
         quote_duckdb_identifier(t.table);
}

std::string lake_check_options(const TABLE_SHARE *share)
{
  const ha_table_option_struct *o= share ? share->option_struct : nullptr;
  if (!o)
    return "";
  bool c= set_option(o->lake_catalog), s= set_option(o->lake_schema),
       t= set_option(o->lake_table);
  if (!c && !s && !t)
    return "";
  if (!(c && s && t))
    return "LAKE_CATALOG, LAKE_SCHEMA and LAKE_TABLE must be given together";
  if (!lake_name_valid(o->lake_catalog))
    return "LAKE_CATALOG must match [A-Za-z0-9_]{1,48}";
  /* Free-form Iceberg names, so only refuse what cannot be a name. */
  for (const char *p : {o->lake_schema, o->lake_table})
    for (const unsigned char *q= (const unsigned char *) p; *q; q++)
      if (*q < 0x20 || *q == 0x7f || *q == '`')
        return "LAKE_SCHEMA and LAKE_TABLE must not contain control "
               "characters or backticks";
  return "";
}

}  // namespace myduck
