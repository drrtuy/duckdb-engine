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

/*
  Function plugin: run_in_duckdb(sql_string)

  Executes a SQL query directly in DuckDB and returns the result as a string.
  Registered as a MariaDB_FUNCTION_PLUGIN alongside the storage engine plugin
  in ha_duckdb.cc's maria_declare_plugin block.
*/

#define MYSQL_SERVER
#include "mariadb.h"
#include "item.h"
#include <mysql/plugin_function.h>

#undef UNKNOWN

#include "sql_acl.h"
#include "privilege.h"

#include "ha_duckdb.h"
#include "duckdb_query.h"
#include "duckdb_manager.h"
#include "duckdb_config.h"

extern my_bool allow_run_in_duckdb;

static bool duckdb_sql_reads_only(const std::string &sql)
{
  static const char *const reads[]= {"SELECT", "PRAGMA", "CHECKPOINT", "SHOW",
                                     "DESCRIBE", "SUMMARIZE"};
  size_t pos= 0;
  while (pos < sql.size())
  {
    size_t end= sql.find(';', pos);
    if (end == std::string::npos)
      end= sql.size();
    size_t i= pos;
    while (i < end && isspace((unsigned char) sql[i]))
      i++;
    if (i < end)
    {
      bool read= false;
      for (const char *word : reads)
      {
        size_t n= strlen(word);
        if (i + n <= end && !strncasecmp(sql.c_str() + i, word, n) &&
            (i + n == end || !isalnum((unsigned char) sql[i + n])))
          read= true;
      }
      if (!read)
        return false;
    }
    pos= end + 1;
  }
  return true;
}

class Item_func_run_in_duckdb : public Item_str_func
{
public:
  Item_func_run_in_duckdb(THD *thd, Item *a) : Item_str_func(thd, a) {}

  LEX_CSTRING func_name_cstring() const override
  {
    static LEX_CSTRING name= {STRING_WITH_LEN("run_in_duckdb")};
    return name;
  }

  bool fix_length_and_dec(THD *) override
  {
    collation.set(&my_charset_bin);
    max_length= 65535;
    set_maybe_null();
    return FALSE;
  }

  String *val_str(String *str) override
  {
    DBUG_ASSERT(fixed());
    THD *thd= current_thd;

    if (!allow_run_in_duckdb)
    {
      my_error(ER_OPTION_PREVENTS_STATEMENT, MYF(0), "--duckdb-allow-run-in-duckdb");
      null_value= 1;
      return NULL;
    }

    if (check_global_access(thd, SUPER_ACL))
    {
      null_value= 1;
      return NULL;
    }

    String *sql_arg= args[0]->val_str(str);
    if ((null_value= args[0]->null_value))
      return NULL;

    std::string sql(sql_arg->ptr(), sql_arg->length());

    if (!myduck::DuckdbManager::IsInitialized())
    {
      my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC,
               "the DuckDB engine is not initialized", "DuckDB");
      null_value= 1;
      return NULL;
    }

    auto conn= myduck::DuckdbManager::CreateConnection();
    if (!conn)
    {
      null_value= 1;
      return NULL;
    }

    bool writes= !duckdb_sql_reads_only(sql);
    if (writes)
      myduck::external_write_epoch++;
    auto res= myduck::duckdb_query(*conn, sql);
    if (writes)
      myduck::external_write_epoch++;
    myduck::stmt_cache_epoch++;

    std::string output= res->HasError() ? res->GetError() : res->ToString();

    if (str->copy(output.c_str(), output.length(), &my_charset_bin))
    {
      null_value= 1;
      return NULL;
    }

    null_value= 0;
    return str;
  }

  Item *shallow_copy(THD *thd) const override
  { return get_item_copy<Item_func_run_in_duckdb>(thd, this); }
};


void duckdb_mark_side_effect_call(THD *thd)
{
  thd->lex->set_stmt_unsafe(LEX::BINLOG_STMT_UNSAFE_SYSTEM_FUNCTION);
  thd->lex->uncacheable(UNCACHEABLE_SIDEEFFECT);
}

class Create_func_run_in_duckdb : public Create_func_arg1
{
public:
  Item *create_1_arg(THD *thd, Item *arg1) override
  {
    duckdb_mark_side_effect_call(thd);
    return new (thd->mem_root) Item_func_run_in_duckdb(thd, arg1);
  }

  static Create_func_run_in_duckdb s_singleton;
};

Create_func_run_in_duckdb Create_func_run_in_duckdb::s_singleton;

Plugin_function plugin_descriptor_function_run_in_duckdb(
    &Create_func_run_in_duckdb::s_singleton);
