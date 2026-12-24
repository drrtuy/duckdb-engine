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
#include "duckdb_commit_order.h"
#include "duckdb/common/string_util.hpp"
#include "duckdb/parser/sql_statement.hpp"

extern my_bool allow_run_in_duckdb;

static bool runs_force_checkpoint(duckdb::Connection &con,
                                  const std::string &sql)
{
  const std::string text= duckdb::StringUtil::Lower(sql);
  if (text.find("checkpoint") == std::string::npos)
    return false;
  try
  {
    for (auto &statement : con.ExtractStatements(sql))
      if (duckdb::StringUtil::Lower(statement->ToString())
              .find("force_checkpoint(") != std::string::npos)
        return true;
    return false;
  }
  catch (const std::exception &)
  {
    return true;
  }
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

    std::string output;
    try
    {
      auto conn= myduck::DuckdbManager::CreateConnection();
      if (!conn)
      {
        null_value= 1;
        return NULL;
      }

      if (duckdb::StringUtil::Contains(duckdb::StringUtil::Lower(sql),
                                       "mdb_commit_order"))
      {
        my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC,
                 "the engine needs mdb_commit_order for crash recovery",
                 "DuckDB");
        null_value= 1;
        return NULL;
      }

      if (runs_force_checkpoint(*conn, sql))
      {
        my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC,
                 "FORCE CHECKPOINT is not allowed, use duckdb_checkpoint(1)",
                 "DuckDB");
        null_value= 1;
        return NULL;
      }

      duckdb::unique_ptr<duckdb::QueryResult> res;
      auto run= [&] { res= myduck::duckdb_query(*conn, sql); };
      /* Better one statement too many than a checkpoint that nobody notices */
      if (duckdb::StringUtil::Contains(duckdb::StringUtil::Lower(sql),
                                       "checkpoint"))
        myduck::commit_order.run_checkpoint(run);
      else
        run();

      output= res->HasError() ? res->GetError() : res->ToString();
    }
    catch (const std::exception &e)
    {
      my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC, e.what(), "DuckDB");
      null_value= 1;
      return NULL;
    }
    catch (...)
    {
      my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC, "unknown exception",
               "DuckDB");
      null_value= 1;
      return NULL;
    }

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
