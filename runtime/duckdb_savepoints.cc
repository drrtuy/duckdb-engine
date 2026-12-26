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
#define MYSQL_SERVER 1
#include <my_global.h>
#include "sql_class.h"

#undef UNKNOWN

#include "duckdb_savepoints.h"

#include "ddl_convertor.h"
#include "duckdb_query.h"
#include "duckdb_types.h"

#include "duckdb.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/common/string_util.hpp"

#include <algorithm>

namespace myduck
{

/* Copying a table takes time and memory, and most tables have a key */
static constexpr uint64_t MOST_COPIED_ROWS= 1000000;

static const std::string ENTRY_COLUMNS= "0::UBIGINT AS \"#mdb_savepoint\", "
                                         "0::UBIGINT AS \"#mdb_change\"";

static bool run(duckdb::Connection &con, const std::string &query,
                std::string &error)
{
  auto result= duckdb_query(con, query);
  if (!result->HasError())
    return false;
  error= result->GetError();
  return true;
}

KeyColumn::KeyColumn(const Field *field)
    : name(quote_duckdb_identifier(field->field_name.str,
                                   field->field_name.length)),
      is_text(field->result_type() == STRING_RESULT &&
              field->cmp_type() != TIME_RESULT)
{
}

std::vector<KeyColumn> key_columns(const TABLE *table)
{
  std::vector<KeyColumn> columns;
  if (table->s->primary_key == MAX_KEY)
    return columns;
  const KEY &key= table->key_info[table->s->primary_key];
  for (uint i= 0; i < key.user_defined_key_parts; i++)
    columns.emplace_back(key.key_part[i].field);
  return columns;
}

std::string list_of(const std::vector<KeyColumn> &keys)
{
  std::string list;
  for (const auto &key : keys)
    list+= (list.empty() ? "" : ", ") + key.name;
  return list;
}

/* GROUP BY these: the column itself would take 'a' and 'A' for one */
static std::string bytes_of(const std::vector<KeyColumn> &keys)
{
  std::string list;
  for (const auto &key : keys)
    list+= (list.empty() ? "" : ", ") +
           (key.is_text ? "encode(" + key.name + "::VARCHAR)" : key.name);
  return list;
}

/* Text by its bytes, too: 'a' and 'A' are two versions of one key */
std::string same_keys(const std::vector<KeyColumn> &keys, const std::string &a,
                      const std::string &b)
{
  std::string condition;
  for (const auto &key : keys)
  {
    const std::string left= a + "." + key.name, right= b + "." + key.name;
    condition+= (condition.empty() ? "" : " AND ") + left + " = " + right;
    if (key.is_text)
      condition+= " AND encode(" + left + "::VARCHAR) = encode(" + right +
                  "::VARCHAR)";
  }
  return condition;
}

/* Without duckdb_ignore_pk DuckDB keeps the keys unique */
static bool has_unique_key(duckdb::Connection &con, const std::string &db,
                           const std::string &table)
{
  const std::string where=
      " WHERE lower(schema_name) = lower(" + duckdb::SQLString::ToString(db) +
      ") AND lower(table_name) = lower(" + duckdb::SQLString::ToString(table) +
      ")";
  auto result= duckdb_query(
      con, "SELECT 1 FROM duckdb_constraints()" + where +
               " AND constraint_type = 'PRIMARY KEY' UNION ALL "
               "SELECT 1 FROM duckdb_indexes()" +
               where + " AND is_unique");
  auto chunk= result->HasError() ? nullptr : result->Fetch();
  return chunk && chunk->size();
}

unsigned Savepoints::set()
{
  m_active.push_back(++m_last_number);
  return m_last_number;
}

void Savepoints::release(unsigned number)
{
  m_active.erase(std::remove(m_active.begin(), m_active.end(), number),
                 m_active.end());
}

bool Savepoints::find_table(duckdb::Connection &con, const RowChange &change,
                            ChangedTable *&table, std::string &error)
{
  const std::string name= quote_duckdb_identifier(change.db) + "." +
                          quote_duckdb_identifier(change.table);
  for (auto &known : m_tables)
    if (known.name == name)
    {
      table= &known;
      return false;
    }
  ChangedTable added;
  added.name= name;
  if (!change.key.empty() && has_unique_key(con, change.db, change.table))
  {
    const std::string number= std::to_string(++m_last_table);
    added.key= change.key;
    added.old_rows= "temp.main.\"#mdb_old_rows_" + number + "\"";
    added.new_keys= "temp.main.\"#mdb_new_keys_" + number + "\"";
    added.oldest= "temp.main.\"#mdb_oldest_" + number + "\"";
    const std::string empty= " FROM " + name + " LIMIT 0";
    if (run(con,
            "CREATE TEMPORARY TABLE " + added.old_rows + " AS SELECT " +
                ENTRY_COLUMNS + ", *" + empty,
            error) ||
        run(con,
            "CREATE TEMPORARY TABLE " + added.new_keys + " AS SELECT " +
                ENTRY_COLUMNS + ", " + list_of(added.key) + empty,
            error))
      return true;
  }
  m_tables.push_back(std::move(added));
  table= &m_tables.back();
  return false;
}

/* The state after a savepoint, unless there is one already */
bool Savepoints::copy(duckdb::Connection &con, ChangedTable &table,
                      std::string &error)
{
  if (!table.copies.empty() && table.copies.back().first >= m_active.back())
    return false;
  auto count= duckdb_query(con, "SELECT count(*) FROM (SELECT 1 FROM " +
                                    table.name + " LIMIT " +
                                    std::to_string(MOST_COPIED_ROWS + 1) + ")");
  auto chunk= count->HasError() ? nullptr : count->Fetch();
  if (!chunk || chunk->GetValue(0, 0).GetValue<uint64_t>() > MOST_COPIED_ROWS)
  {
    error= count->HasError()
               ? count->GetError()
               : "after a SAVEPOINT a table of this size needs a primary key to "
                 "be changed";
    return true;
  }
  const std::string name=
      "temp.main.\"#mdb_copy_" + std::to_string(++m_last_table) + "\"";
  if (run(con, "CREATE TEMPORARY TABLE " + name + " AS SELECT * FROM " +
                   table.name,
          error))
    return true;
  table.copies.emplace_back(m_active.back(), name);
  return false;
}

bool Savepoints::before_change(duckdb::Connection &con, const RowChange &change,
                               std::string &error)
{
  ChangedTable *table;
  if (!are_set() || (!change.changes && !change.adds))
    return false;
  if (find_table(con, change, table, error))
    return true;
  if (table->key.empty())
    return copy(con, *table, error);
  const std::string entry= " SELECT " + std::to_string(m_active.back()) + ", " +
                           std::to_string(++m_last_change) + ", ";
  return (change.changes &&
          run(con,
              "INSERT INTO " + table->old_rows + entry + "t.* FROM " +
                  table->name + " t" + change.changed,
              error)) ||
         (change.adds &&
          run(con,
              "INSERT INTO " + table->new_keys + entry + "* FROM (" +
                  change.added + ")",
              error));
}

static std::string since(unsigned number)
{
  return " WHERE \"#mdb_savepoint\" >= " + std::to_string(number);
}

/* The first change of a key says what was there */
bool Savepoints::find_oldest(duckdb::Connection &con, const ChangedTable &table,
                             unsigned number, std::string &error)
{
  if (table.key.empty())
    return false;
  const std::string keys= list_of(table.key);
  std::string any_keys;
  for (const auto &key : table.key)
    any_keys+= ", any_value(" + key.name + ") AS " + key.name;
  return run(con,
             "CREATE TEMPORARY TABLE " + table.oldest +
                 " AS SELECT min(\"#mdb_change\") AS \"#mdb_change\"" +
                 any_keys + " FROM (SELECT \"#mdb_change\", " + keys +
                 " FROM " + table.old_rows + since(number) +
                 " UNION ALL SELECT \"#mdb_change\", " + keys + " FROM " +
                 table.new_keys + since(number) + ") GROUP BY " +
                 bytes_of(table.key),
             error);
}

bool Savepoints::remove_new_rows(duckdb::Connection &con,
                                 const ChangedTable &table, unsigned number,
                                 std::string &error)
{
  if (table.key.empty())
  {
    const bool is_copied= !table.copies.empty() &&
                          table.copies.back().first >= number;
    return is_copied && run(con, "DELETE FROM " + table.name, error);
  }
  return run(con,
             "DELETE FROM " + table.name + " t USING " + table.oldest +
                 " e WHERE " + same_keys(table.key, "t", "e") +
                 " AND NOT EXISTS (SELECT 1 FROM " + table.old_rows +
                 " o WHERE o.\"#mdb_change\" = e.\"#mdb_change\" AND " +
                 same_keys(table.key, "o", "e") + ")",
             error);
}

/* The old version of each changed row */
static std::string old_versions(const std::string &old_rows,
                                const std::string &oldest,
                                const std::vector<KeyColumn> &key)
{
  return "(SELECT o.* EXCLUDE (\"#mdb_savepoint\", \"#mdb_change\") FROM " +
         old_rows + " o JOIN " + oldest +
         " e ON o.\"#mdb_change\" = e.\"#mdb_change\" AND " +
         same_keys(key, "o", "e") + ") o";
}

bool Savepoints::insert_old_rows(duckdb::Connection &con,
                                 const ChangedTable &table, unsigned number,
                                 std::string &error)
{
  if (table.key.empty())
  {
    const auto first= std::find_if(
        table.copies.begin(), table.copies.end(),
        [&](const auto &copy) { return copy.first >= number; });
    return first != table.copies.end() &&
           run(con,
               "INSERT INTO " + table.name + " SELECT * FROM " + first->second,
               error);
  }
  return run(con,
             "INSERT INTO " + table.name + " SELECT * FROM " +
                 old_versions(table.old_rows, table.oldest, table.key) +
                 " WHERE NOT EXISTS (SELECT 1 FROM " + table.name +
                 " t WHERE " + same_keys(table.key, "t", "o") + ")",
             error);
}

/* A row that is still there is changed in place, for a FOREIGN KEY to it */
bool Savepoints::set_back_rows(duckdb::Connection &con,
                               const ChangedTable &table, std::string &error)
{
  if (table.key.empty())
    return false;
  const std::string rows=
      old_versions(table.old_rows, table.oldest, table.key);
  auto columns= duckdb_query(con, "SELECT * FROM " + table.name + " LIMIT 0");
  if (columns->HasError())
  {
    error= columns->GetError();
    return true;
  }
  std::string values;
  /*
    DuckDB replaces a row whose FOREIGN KEY is set, also to the same value, and
    refuses that if the row has children
  */
  auto is_reference= [&](const std::string &name) {
    for (const auto &columns : table.references)
      for (const auto &column : columns)
        if (duckdb::StringUtil::CIEquals(column, name))
          return true;
    return false;
  };
  for (duckdb::idx_t i= 0; i < columns->ColumnCount(); i++)
  {
    const std::string name=
        quote_duckdb_identifier(columns->GetNames()[i].GetIdentifierName());
    if (!is_reference(name) &&
        std::none_of(table.key.begin(), table.key.end(),
                     [&](const KeyColumn &key) { return key.name == name; }))
      values+= (values.empty() ? "" : ", ") + name + " = o." + name;
  }
  for (const auto &columns : table.references)
  {
    std::string set, differs;
    for (const auto &column : columns)
      if (std::none_of(table.key.begin(), table.key.end(),
                       [&](const KeyColumn &key) {
                         return duckdb::StringUtil::CIEquals(key.name, column);
                       }))
      {
        set+= (set.empty() ? "" : ", ") + column + " = o." + column;
        differs+= (differs.empty() ? "" : " OR ") + ("t." + column) +
                  " IS DISTINCT FROM o." + column;
      }
    if (!set.empty() &&
        run(con,
            "UPDATE " + table.name + " t SET " + set + " FROM " + rows +
                " WHERE " + same_keys(table.key, "t", "o") + " AND (" +
                differs + ")",
            error))
      return true;
  }
  return !values.empty() &&
         run(con,
             "UPDATE " + table.name + " t SET " + values + " FROM " + rows +
                 " WHERE " + same_keys(table.key, "t", "o"),
             error);
}

bool Savepoints::forget_since(duckdb::Connection &con, ChangedTable &table,
                              unsigned number, std::string &error)
{
  while (!table.copies.empty() && table.copies.back().first >= number)
  {
    if (run(con, "DROP TABLE " + table.copies.back().second, error))
      return true;
    table.copies.pop_back();
  }
  return !table.key.empty() &&
         (run(con, "DELETE FROM " + table.old_rows + since(number), error) ||
          run(con, "DELETE FROM " + table.new_keys + since(number), error) ||
          run(con, "DROP TABLE " + table.oldest, error));
}

/* Parents before their children */
bool Savepoints::sort_by_foreign_keys(duckdb::Connection &con,
                                      std::string &error)
{
  if (m_tables.empty())
    return false;
  auto found= duckdb_query(
      con, "SELECT schema_name, table_name, referenced_table, "
           "constraint_column_names FROM duckdb_constraints() WHERE constraint_type = 'FOREIGN KEY' AND "
           "database_name = current_database()");
  if (found->HasError())
  {
    error= found->GetError();
    return true;
  }
  auto find= [&](const std::string &db, const std::string &table) {
    const std::string name=
        quote_duckdb_identifier(db) + "." + quote_duckdb_identifier(table);
    return std::find_if(m_tables.begin(), m_tables.end(),
                        [&](const ChangedTable &known) {
                          return duckdb::StringUtil::CIEquals(known.name, name);
                        });
  };
  for (auto &table : m_tables)
  {
    table.is_parent= false;
    table.depth= 0;
    table.references.clear();
  }
  std::vector<std::pair<ChangedTable *, ChangedTable *>> links;
  while (auto chunk= found->Fetch())
    for (duckdb::idx_t i= 0; i < chunk->size(); i++)
    {
      const std::string db= chunk->GetValue(0, i).ToString();
      const auto child= find(db, chunk->GetValue(1, i).ToString());
      const auto parent= find(db, chunk->GetValue(2, i).ToString());
      if (child != m_tables.end())
      {
        const duckdb::Value columns= chunk->GetValue(3, i);
        child->references.emplace_back();
        for (const auto &column : duckdb::ListValue::GetChildren(columns))
          child->references.back().push_back(
              quote_duckdb_identifier(column.ToString()));
      }
      if (child == m_tables.end() || parent == m_tables.end() ||
          child == parent)
        continue;
      parent->is_parent= true;
      links.emplace_back(&*parent, &*child);
    }
  for (size_t round= 0; round < m_tables.size(); round++)
    for (const auto &link : links)
      link.second->depth= std::max(link.second->depth, link.first->depth + 1);
  std::stable_sort(m_tables.begin(), m_tables.end(),
                   [](const ChangedTable &a, const ChangedTable &b) {
                     return a.depth < b.depth;
                   });
  return false;
}

/*
  New children go first. Then the deleted rows come, parents before children, and
  the changed ones are set back, children first: DuckDB does not change the
  FOREIGN KEY of a row that has children. New parents go last. The key
  of a parent is not one of text that ignores case, so that old and new rows of
  it are never in each other's way.
*/
bool Savepoints::rollback_to(duckdb::Connection &con, unsigned number,
                             std::string &error)
{
  const auto savepoint= std::find(m_active.begin(), m_active.end(), number);
  if (savepoint == m_active.end())
  {
    error= "the savepoint is not known";
    return true;
  }
  m_active.erase(std::next(savepoint), m_active.end());
  if (sort_by_foreign_keys(con, error))
    return true;
  for (const auto &table : m_tables)
    if (find_oldest(con, table, number, error) ||
        (!table.is_parent && remove_new_rows(con, table, number, error)))
      return true;
  for (const auto &table : m_tables)
    if (insert_old_rows(con, table, number, error))
      return true;
  for (auto table= m_tables.rbegin(); table != m_tables.rend(); ++table)
    if (set_back_rows(con, *table, error))
      return true;
  for (auto table= m_tables.rbegin(); table != m_tables.rend(); ++table)
    if ((table->is_parent && remove_new_rows(con, *table, number, error)) ||
        forget_since(con, *table, number, error))
      return true;
  return false;
}

bool Savepoints::drop_all(duckdb::Connection &con, std::string &error)
{
  for (const auto &table : m_tables)
  {
    std::vector<std::string> names;
    if (!table.key.empty())
      names= {table.old_rows, table.new_keys};
    for (const auto &copy : table.copies)
      names.push_back(copy.second);
    for (const auto &name : names)
      if (run(con, "DROP TABLE " + name, error))
        return true;
  }
  forget_all();
  return false;
}

} // namespace myduck
