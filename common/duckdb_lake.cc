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

#include <cctype>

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

UrlPrefixMatch remote_url_prefix_match(const std::string &list,
                                       const std::string &url)
{
  bool any= false;
  for (size_t pos= 0; pos <= list.size();)
  {
    size_t comma= list.find(',', pos);
    if (comma == std::string::npos)
      comma= list.size();
    size_t b= pos, e= comma;
    while (b < e && list[b] == ' ')
      b++;
    while (e > b && list[e - 1] == ' ')
      e--;
    pos= comma + 1;
    if (e == b)
      continue;
    any= true;
    size_t n= e - b;
    if (url.compare(0, n, list, b, n) == 0 &&
        (list[e - 1] == '/' || url.size() == n))
      return UrlPrefixMatch::ALLOWED;
  }
  return any ? UrlPrefixMatch::NOT_LISTED : UrlPrefixMatch::LIST_EMPTY;
}

bool has_dotdot_component(const std::string &path)
{
  for (size_t pos= 0; pos <= path.size();)
  {
    size_t next= path.find_first_of("/\\", pos);
    if (next == std::string::npos)
      next= path.size();
    if (path.compare(pos, next - pos, "..") == 0)
      return true;
    pos= next + 1;
  }
  return false;
}

bool url_has_dotdot(const std::string &url)
{
  std::string s;
  for (size_t i= 0; i < url.size(); i++)
  {
    if (url[i] == '%' && i + 2 < url.size())
    {
      std::string hex= url.substr(i + 1, 2);
      for (char &c : hex)
        c= (char) tolower((unsigned char) c);
      if (hex == "2e" || hex == "2f" || hex == "5c")
      {
        s+= hex == "2e" ? '.' : '/';
        i+= 2;
        continue;
      }
    }
    s+= url[i];
  }
  return has_dotdot_component(s);
}

LakeEndpoint lake_check_endpoint(const std::string &url,
                                 const std::string &prefixes)
{
  if (url.empty())
    return LakeEndpoint::INVALID;
  for (unsigned char c : url)
    if (c < 0x20 || c == 0x7f || c == '`')
      return LakeEndpoint::INVALID;
  std::string scheme= url.substr(0, 8);
  for (char &c : scheme)
    c= (char) tolower((unsigned char) c);
  if (scheme.compare(0, 7, "http://") != 0 && scheme != "https://")
    return LakeEndpoint::SCHEME;
  if (url_has_dotdot(url))
    return LakeEndpoint::DOTDOT;
  switch (remote_url_prefix_match(prefixes,
                                  url.back() == '/' ? url : url + "/"))
  {
  case UrlPrefixMatch::ALLOWED:
    return LakeEndpoint::OK;
  case UrlPrefixMatch::NOT_LISTED:
    return LakeEndpoint::NOT_LISTED;
  case UrlPrefixMatch::LIST_EMPTY:
    break;
  }
  return LakeEndpoint::LIST_EMPTY;
}

const char *lake_endpoint_reason(LakeEndpoint result)
{
  switch (result)
  {
  case LakeEndpoint::OK:
    return "allowed";
  case LakeEndpoint::INVALID:
    return "not a valid URL";
  case LakeEndpoint::SCHEME:
    return "not an http:// or https:// URL";
  case LakeEndpoint::DOTDOT:
    return "contains '..'";
  case LakeEndpoint::NOT_LISTED:
    return "not in duckdb_remote_url_prefixes";
  case LakeEndpoint::LIST_EMPTY:
    break;
  }
  return "duckdb_remote_url_prefixes is empty";
}

std::string lake_alias(const std::string &catalog)
{
  return "__lake_" + catalog;
}

static inline bool set_option(const char *opt)
{
  return opt && *opt;
}

/*
  The parsed table options of a share.  MariaDB 12.3 renamed
  TABLE_SHARE::option_struct to option_struct_table (MDEV-37815); take
  whichever member the server headers declare instead of guessing from
  MYSQL_VERSION_ID.
*/
template <typename Share>
static auto share_options(const Share *share, int)
    -> decltype(share->option_struct_table)
{
  return share->option_struct_table;
}

template <typename Share>
static auto share_options(const Share *share, long)
    -> decltype(share->option_struct)
{
  return share->option_struct;
}

static const ha_table_option_struct *lake_options(const TABLE_SHARE *share)
{
  return share ? share_options(share, 0) : nullptr;
}

bool lake_target(const TABLE_SHARE *share, LakeTarget &out)
{
  const ha_table_option_struct *o= lake_options(share);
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
  const ha_table_option_struct *o= lake_options(share);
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
