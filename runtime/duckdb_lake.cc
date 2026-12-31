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

/* DuckDB-side parts of Iceberg lake tables; see common/duckdb_lake.h. */

#include "duckdb_lake.h"
#include "duckdb_manager.h"
#include "duckdb_types.h"
#include "ddl_convertor.h"

#define MYSQL_SERVER 1
#include <my_global.h>
#include "mysqld.h"
#include "log.h"
#include "sql_class.h"
#include "table.h"
#include "field.h"

#undef UNKNOWN

#include <sys/stat.h>
#include <cerrno>
#include <cctype>
#include <vector>

extern my_bool duckdb_lake_enabled;
extern char *duckdb_lake_secret_directory;
extern char *duckdb_remote_url_prefixes;

/* sql_show.cc; not declared in the plugin SDK headers (as in ha_rocksdb.cc) */
void ignore_db_dirs_append(const char *dirname_arg);

/* The default secret directory, inside the data directory. */
static const char LAKE_SECRET_DIRECTORY[]= ".duckdb_lake_secrets";

namespace myduck
{

std::string lake_literal(const std::string &s)
{
  std::string r(1, '\'');
  for (char c : s)
  {
    if (c == '\'')
      r+= c;
    r+= c;
  }
  return r + '\'';
}

std::string lake_attach_sql(const std::string &catalog,
                            const std::string &warehouse,
                            const std::string &uri, const std::string &secret)
{
  std::string sql= "ATTACH " + lake_literal(warehouse) + " AS " +
                   quote_duckdb_identifier(lake_alias(catalog)) +
                   " (TYPE iceberg, ";
  if (secret.empty())
    sql+= "AUTHORIZATION_TYPE 'none', ";
  else
    sql+= "SECRET " + quote_duckdb_identifier(secret) + ", ";
  /* READ_ONLY: DuckDB itself refuses to write through the catalog. */
  return sql + "URI " + lake_literal(uri) + ", READ_ONLY)";
}

static bool run(duckdb::Connection &con, const std::string &sql,
                std::string *error= nullptr)
{
  auto res= con.Query(sql);
  if (!res || res->HasError())
  {
    if (error)
      *error= res ? res->GetError() : "no result";
    return false;
  }
  return true;
}

typedef std::vector<std::vector<duckdb::Value>> Rows;

/* Drain a result into rows; the helper queries here are small. */
static Rows fetch_rows(duckdb::QueryResult &res)
{
  Rows rows;
  while (auto chunk= res.Fetch())
  {
    if (chunk->size() == 0)
      break;
    for (duckdb::idx_t r= 0; r < chunk->size(); r++)
    {
      std::vector<duckdb::Value> row;
      for (duckdb::idx_t c= 0; c < chunk->ColumnCount(); c++)
        row.push_back(chunk->GetValue(c, r));
      rows.push_back(std::move(row));
    }
  }
  return rows;
}

/* The first cell of a count(*) query; 0 on any failure. */
static int64_t count_of(duckdb::Connection &con, const std::string &sql)
{
  auto res= con.Query(sql);
  if (!res || res->HasError())
    return 0;
  Rows rows= fetch_rows(*res);
  return rows.empty() || rows[0][0].IsNull() ? 0
                                              : rows[0][0].GetValue<int64_t>();
}

static std::string upper(std::string s)
{
  for (char &c : s)
    c= (char) toupper((unsigned char) c);
  return s;
}

static std::string lower(std::string s)
{
  for (char &c : s)
    c= (char) tolower((unsigned char) c);
  return s;
}

/*
  The same type under DuckDB's two spellings compares equal.  The collation
  of a string column is the engine's business (the session's default
  collation applies to lake columns), not part of the Iceberg schema.
*/
static std::string normalize_type(std::string t)
{
  t= upper(t);
  size_t collate= t.find(" COLLATE ");
  if (collate != std::string::npos)
    t.resize(collate);
  if (t == "DATETIME")
    return "TIMESTAMP";
  if (t == "TIMESTAMPTZ")
    return "TIMESTAMP WITH TIME ZONE";
  if (t == "INT" || t == "INT4" || t == "SIGNED")
    return "INTEGER";
  if (t == "INT8" || t == "LONG")
    return "BIGINT";
  if (t == "FLOAT4" || t == "REAL")
    return "FLOAT";
  if (t == "FLOAT8")
    return "DOUBLE";
  if (t == "STRING" || t == "TEXT")
    return "VARCHAR";
  return t;
}

bool lake_catalog_registered(duckdb::Connection &con,
                             const std::string &catalog)
{
  if (!lake_name_valid(catalog))
    return false;
  return count_of(con, "SELECT count(*) FROM " +
                           quote_duckdb_identifier(LAKE_REGISTRY_SCHEMA) +
                           ".catalogs WHERE name = " + lake_literal(catalog)) >
         0;
}

std::string lake_check_columns(duckdb::Connection &con, TABLE *form,
                               const LakeTarget &target)
{
  auto res= con.Query("DESCRIBE SELECT * FROM " + lake_qualified(target));
  if (!res || res->HasError())
    return "cannot read the Iceberg table " + target.schema + "." +
           target.table + " in catalog " + target.catalog + ": " +
           (res ? res->GetError() : std::string("no result"));

  Rows lake= fetch_rows(*res);
  size_t lake_cols= lake.size();
  if (lake_cols != form->s->fields)
    return "the table has " + std::to_string(form->s->fields) +
           " columns, the Iceberg table has " + std::to_string(lake_cols);

  for (uint i= 0; i < form->s->fields; i++)
  {
    Field *f= form->field[i];
    std::string name(f->field_name.str, f->field_name.length);
    std::string lake_name= lake[i][0].ToString();
    std::string lake_type= normalize_type(lake[i][1].ToString());
    std::string my_type= normalize_type(FieldConvertor::convert_type(f));
    if (lower(name) != lower(lake_name))
      return "column " + std::to_string(i + 1) + " is named '" + name +
             "' but the Iceberg column is '" + lake_name + "'";
    if (my_type != lake_type)
      return "column '" + name + "' maps to " + my_type +
             " in DuckDB but the Iceberg column is " + lake_type;
  }
  return "";
}

std::string lake_view_sql(TABLE *form, const std::string &db,
                          const std::string &table, const LakeTarget &target)
{
  std::string cols;
  for (uint i= 0; i < form->s->fields; i++)
  {
    if (i)
      cols+= ", ";
    cols+= quote_duckdb_identifier(form->field[i]->field_name.str,
                                   form->field[i]->field_name.length);
  }
  return "CREATE SCHEMA IF NOT EXISTS " + quote_duckdb_identifier(db) + ";" +
         "CREATE VIEW " + quote_duckdb_identifier(db) + "." +
         quote_duckdb_identifier(table) + " AS SELECT " + cols + " FROM " +
         lake_qualified(target) + ";";
}

bool lake_view_exists(duckdb::Connection &con, const std::string &db,
                      const std::string &table)
{
  return count_of(con, "SELECT count(*) FROM duckdb_views() WHERE NOT "
                       "internal AND database_name = current_database() AND "
                       "schema_name = " + lake_literal(db) +
                       " AND view_name = " + lake_literal(table)) > 0;
}

/*
  The OAuth2 token endpoint a secret was created with
  (duckdb_lake_secret_create()); empty for a bearer-token secret, which has
  none.  DuckDB lists the secret as "key=value;..." with the sensitive
  values redacted; the endpoint is not one of them.  Returns false when the
  secret cannot be read.
*/
static bool lake_secret_token_uri(duckdb::Connection &con,
                                  const std::string &secret, std::string &uri)
{
  static const char KEY[]= ";oauth2_server_uri=";
  uri.clear();
  auto res= con.Query("SELECT secret_string FROM duckdb_secrets() WHERE "
                      "name = " + lake_literal(secret));
  if (!res || res->HasError())
    return false;
  Rows rows= fetch_rows(*res);
  if (rows.empty() || rows[0][0].IsNull())
    return false;
  std::string text= rows[0][0].ToString();
  size_t at= text.find(KEY);
  if (at == std::string::npos)
    return true;
  at+= sizeof(KEY) - 1;
  uri= text.substr(at, text.find(';', at) - at);
  return true;
}

void lake_init(duckdb::Connection &con)
{
  /*
    A directory of the data directory is a database to the server, and the
    default secret directory is not a valid name for one: every SHOW
    DATABASES would log an error.  The directory of an earlier run stays
    when the feature is turned off, so it is ignored then as well.  Has an
    effect while the server starts, which is when this runs.
  */
  std::string default_dir=
      std::string(mysql_real_data_home) + LAKE_SECRET_DIRECTORY;
  struct stat st;
  if (duckdb_lake_enabled || stat(default_dir.c_str(), &st) == 0)
    ignore_db_dirs_append(LAKE_SECRET_DIRECTORY);

  if (!duckdb_lake_enabled)
    return;
  if (!lake_compiled_in())
    throw std::runtime_error(
        "duckdb_lake_enabled=ON needs a build with -DWITH_DUCKDB_LAKE=ON");

  /* Persistent secrets: a private directory, readable by mysqld only. */
  std::string dir;
  if (duckdb_lake_secret_directory && *duckdb_lake_secret_directory)
    dir= duckdb_lake_secret_directory;
  else
    dir= default_dir;
  if (mkdir(dir.c_str(), 0700) != 0 && errno != EEXIST)
    throw std::runtime_error("cannot create duckdb_lake_secret_directory '" +
                             dir + "': " + strerror(errno));
  if (stat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) ||
      (st.st_mode & 077) != 0)
    throw std::runtime_error("duckdb_lake_secret_directory '" + dir +
                             "' must be a directory with mode 0700");

  std::string err;
  if (!run(con, "SET secret_directory=" + lake_literal(dir), &err))
    throw std::runtime_error("SET secret_directory failed: " + err);
  if (!run(con, "CREATE SCHEMA IF NOT EXISTS " +
                    quote_duckdb_identifier(LAKE_REGISTRY_SCHEMA), &err) ||
      !run(con, "CREATE TABLE IF NOT EXISTS " +
                    quote_duckdb_identifier(LAKE_REGISTRY_SCHEMA) +
                    ".catalogs (name VARCHAR PRIMARY KEY, "
                    "warehouse VARCHAR NOT NULL, uri VARCHAR NOT NULL, "
                    "secret VARCHAR)", &err))
    throw std::runtime_error("cannot create the lake registry: " + err);

  auto rows= con.Query("SELECT name, warehouse, uri, coalesce(secret, '') "
                       "FROM " + quote_duckdb_identifier(LAKE_REGISTRY_SCHEMA) +
                       ".catalogs ORDER BY name");
  if (!rows || rows->HasError())
    throw std::runtime_error("cannot read the lake registry");
  /*
    The registry holds what duckdb_remote_url_prefixes allowed when the
    catalog was attached.  The list may have changed since: ask it again,
    so that an endpoint the administrator removed (or every endpoint, with
    an empty list) is not contacted by this server any more.  Set from the
    configuration by now; no session can change it yet.
  */
  std::string prefixes=
      duckdb_remote_url_prefixes ? duckdb_remote_url_prefixes : "";
  for (const auto &row : fetch_rows(*rows))
  {
    std::string name= row[0].ToString();
    if (!lake_name_valid(name))
      continue;
    std::string uri= row[2].ToString(), secret= row[3].ToString();
    LakeEndpoint allowed= lake_check_endpoint(uri, prefixes);
    if (allowed != LakeEndpoint::OK)
    {
      sql_print_warning("DuckDB: lake catalog '%s' is not attached: its "
                        "endpoint is refused: %s", name.c_str(),
                        lake_endpoint_reason(allowed));
      continue;
    }
    /* Attaching with the secret asks its token endpoint for a token. */
    std::string token_uri;
    if (!secret.empty() && !lake_secret_token_uri(con, secret, token_uri))
    {
      sql_print_warning("DuckDB: lake catalog '%s' is not attached: cannot "
                        "read its secret '%s'", name.c_str(), secret.c_str());
      continue;
    }
    if (!token_uri.empty() &&
        (allowed= lake_check_endpoint(token_uri, prefixes)) !=
            LakeEndpoint::OK)
    {
      sql_print_warning("DuckDB: lake catalog '%s' is not attached: the "
                        "OAuth2 endpoint of its secret '%s' is refused: %s",
                        name.c_str(), secret.c_str(),
                        lake_endpoint_reason(allowed));
      continue;
    }
    if (run(con, lake_attach_sql(name, row[1].ToString(), uri, secret), &err))
      sql_print_information("DuckDB: lake catalog '%s' attached",
                            name.c_str());
    else
      sql_print_warning("DuckDB: lake catalog '%s' could not be attached: %s",
                        name.c_str(), err.c_str());
  }
}

}  // namespace myduck
