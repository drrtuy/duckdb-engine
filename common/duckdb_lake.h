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

/*
  Iceberg lake tables (MDEV-41384).

  A lake table is an ENGINE=DuckDB table whose data lives in an Iceberg
  table of a REST catalog attached to DuckDB:

    CREATE TABLE t (...) ENGINE=DuckDB
      LAKE_CATALOG='lake' LAKE_SCHEMA='demo' LAKE_TABLE='events';

  The MariaDB table definition holds only the three names.  Endpoint and
  credentials belong to the catalog, which an administrator registers with
  duckdb_lake_attach() and a DuckDB secret created by
  duckdb_lake_secret_create(); neither ever reaches the .frm file or
  SHOW CREATE TABLE.

  Reads go through a DuckDB view named like the MariaDB table, so the
  SELECT pushdown needs no special case.  Lake tables are read-only: every
  write (INSERT, REPLACE, LOAD DATA, UPDATE, DELETE, TRUNCATE) and ALTER
  TABLE is refused, and the catalog is attached READ_ONLY, so MariaDB never
  changes the data or the schema of the Iceberg table.  DROP and RENAME act
  on the mapping only.
*/

#pragma once

#include <string>

namespace duckdb
{
class Connection;
}

struct TABLE;
struct TABLE_SHARE;

/* Parsed LAKE_* table options (handlerton::table_options). */
struct ha_table_option_struct
{
  const char *lake_catalog;
  const char *lake_schema;
  const char *lake_table;
};

namespace myduck
{

/* Internal DuckDB schema holding the catalog registry. */
constexpr char LAKE_REGISTRY_SCHEMA[]= "__mdb_lake";

/* Whether this build links DuckDB's iceberg and avro extensions. */
bool lake_compiled_in();

/* Catalog, secret and lake names: [A-Za-z0-9_]{1,48}. */
bool lake_name_valid(const std::string &name);

/*
  Matching of a URL against the duckdb_remote_url_prefixes list.  A prefix
  matches only if it ends with '/' (or equals the whole URL), so each entry
  pins a host: https://host would otherwise also accept
  https://host.evil.com/ or https://host@evil/.
*/
enum class UrlPrefixMatch
{
  ALLOWED,
  NOT_LISTED,
  LIST_EMPTY
};
UrlPrefixMatch remote_url_prefix_match(const std::string &prefixes,
                                       const std::string &url);

/* Whether a path has a ".." component ('/' and '\' separate). */
bool has_dotdot_component(const std::string &path);

/*
  A remote server may normalize "/a/../b" (also percent-encoded) to "/b",
  which would escape the path of a duckdb_remote_url_prefixes entry.
*/
bool url_has_dotdot(const std::string &url);

/*
  Whether a catalog or OAuth2 token endpoint may be contacted: these receive
  the credentials, so they get the same allow-list as remote file reads.
  Only http(s) is accepted, and no '..'.  Asked when the endpoint is
  registered (duckdb_udf_wrappers.cc) and again with the list of the day
  when it is restored at startup (lake_init()): a prefix the administrator
  removed is not contacted after the restart.
*/
enum class LakeEndpoint
{
  OK,
  INVALID,
  SCHEME,
  DOTDOT,
  NOT_LISTED,
  LIST_EMPTY
};
LakeEndpoint lake_check_endpoint(const std::string &url,
                                 const std::string &prefixes);
/* For a log line; the SQL functions raise their own errors. */
const char *lake_endpoint_reason(LakeEndpoint result);

/* The DuckDB database name a registered catalog is attached as. */
std::string lake_alias(const std::string &catalog);

struct LakeTarget
{
  std::string catalog;
  std::string schema;
  std::string table;
};

/* True when the share carries LAKE_* options; fills the target. */
bool lake_target(const TABLE_SHARE *share, LakeTarget &out);

/* "alias"."schema"."table", every part quoted. */
std::string lake_qualified(const LakeTarget &target);

/*
  Options on the table definition must be all three or none; a catalog
  name must be valid.  Returns an empty string when fine.
*/
std::string lake_check_options(const TABLE_SHARE *share);

/* Whether the catalog is registered (and so attached). */
bool lake_catalog_registered(duckdb::Connection &con,
                             const std::string &catalog);

/*
  Compare the MariaDB columns with the Iceberg table's.  The columns must
  match in count, order, name (case-insensitive) and DuckDB type.
  Returns an empty string when they match.  The caller has validated the
  MariaDB fields themselves (create_lake_table() in ha_duckdb.cc).
*/
std::string lake_check_columns(duckdb::Connection &con, TABLE *form,
                               const LakeTarget &target);

/* CREATE VIEW "db"."table" over the Iceberg table. */
std::string lake_view_sql(TABLE *form, const std::string &db,
                          const std::string &table, const LakeTarget &target);

/* Whether "db"."table" is a lake view of ours (used by DROP/RENAME). */
bool lake_view_exists(duckdb::Connection &con, const std::string &db,
                      const std::string &table);

/* A DuckDB string literal (quotes doubled). */
std::string lake_literal(const std::string &s);

/*
  The ATTACH statement of a catalog, always READ_ONLY.  An empty secret
  means a catalog that needs no authorisation (AUTHORIZATION_TYPE 'none').
*/
std::string lake_attach_sql(const std::string &catalog,
                            const std::string &warehouse,
                            const std::string &uri, const std::string &secret);

/*
  Plugin initialisation: create the registry and re-attach the registered
  catalogs.  A catalog that cannot be attached, or whose endpoint (or the
  token endpoint of its secret) duckdb_remote_url_prefixes no longer allows,
  is logged and skipped; its tables fail when used, the server still starts.
*/
void lake_init(duckdb::Connection &con);

}  // namespace myduck
