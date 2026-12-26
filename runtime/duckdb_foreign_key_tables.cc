#include <my_global.h>
#include "sql_class.h"
#undef UNKNOWN

#include "duckdb_foreign_key_tables.h"

#include "duckdb.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/blob.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parser/constraints/foreign_key_constraint.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"

#include <algorithm>
#include <set>

#include "ddl_convertor.h"
#include "duckdb_foreign_key.h"
#include "duckdb_query.h"

namespace myduck
{

static const std::string NOTE= "mdb_foreign_keys:";
static const std::string SAVED_ROWS= "mdb_saved_rows_";

using NewNames= std::map<std::string, std::string>;

static std::string quoted(const std::string &db, const std::string &table)
{
  return quote_duckdb_identifier(db) + "." + quote_duckdb_identifier(table);
}

static void run(duckdb::Connection &con, const std::string &query)
{
  auto result= duckdb_query(con, query);
  if (result->HasError())
    result->ThrowError();
}

/** The definition of the table, or nullptr if there is no such table */
static duckdb::unique_ptr<duckdb::CreateTableInfo>
definition(duckdb::Connection &con, const std::string &db,
           const std::string &table)
{
  duckdb::unique_ptr<duckdb::CreateTableInfo> found;
  auto &context= *con.context;
  context.RunFunctionInTransaction([&]() {
    auto entry= duckdb::Catalog::GetEntry<duckdb::TableCatalogEntry>(
        context,
        duckdb::QualifiedName(duckdb::Identifier::InvalidCatalog(),
                              duckdb::Identifier(db), duckdb::Identifier(table)),
        duckdb::OnEntryNotFound::RETURN_NULL);
    if (entry)
      found= duckdb::unique_ptr_cast<duckdb::CreateInfo,
                                     duckdb::CreateTableInfo>(entry->GetInfo());
  });
  return found;
}

static std::string text(const duckdb::Identifier &name)
{
  return name.GetIdentifierName();
}

template <class Function>
static void for_each_key(const duckdb::CreateTableInfo &info, bool as_child,
                         Function function)
{
  for (const auto &constraint : info.constraints)
  {
    if (constraint->type != duckdb::ConstraintType::FOREIGN_KEY)
      continue;
    const auto &key= constraint->Cast<duckdb::ForeignKeyConstraint>();
    if ((key.info.type == duckdb::ForeignKeyType::FK_TYPE_FOREIGN_KEY_TABLE) ==
        as_child)
      function(key);
  }
}

bool has_foreign_keys(duckdb::Connection &con, const std::string &db,
                      const std::string &table)
{
  bool found= false;
  const auto info= definition(con, db, table);
  if (info)
    for (const bool as_child : {true, false})
      for_each_key(*info, as_child,
                   [&](const duckdb::ForeignKeyConstraint &) { found= true; });
  return found;
}

/** Adds the table after all tables that depend on it */
static void add_dependents(duckdb::Connection &con, const std::string &db,
                           const std::string &table,
                           std::vector<std::string> &tables)
{
  const auto info= definition(con, db, table);
  if (!info)
    return;
  for_each_key(*info, false, [&](const duckdb::ForeignKeyConstraint &key) {
    const std::string child= text(key.info.table);
    if (std::none_of(tables.begin(), tables.end(), [&](const auto &known) {
          return duckdb::StringUtil::CIEquals(known, child);
        }))
      add_dependents(con, db, child, tables);
  });
  tables.push_back(text(info->GetTableName()));
}

std::vector<std::string> dependent_tables(duckdb::Connection &con,
                                          const std::string &db,
                                          const std::string &table)
{
  std::vector<std::string> tables;
  add_dependents(con, db, table, tables);
  if (!tables.empty())
    tables.pop_back();
  return tables;
}

std::vector<std::string> parents_of(duckdb::Connection &con,
                                    const std::string &db,
                                    const std::string &table)
{
  std::set<std::string> parents;
  if (const auto info= definition(con, db, table))
    for_each_key(*info, true, [&](const duckdb::ForeignKeyConstraint &key) {
      parents.insert(text(key.info.table));
    });
  return {parents.begin(), parents.end()};
}

std::vector<std::string> changed_with_table(duckdb::Connection &con,
                                            const std::string &db,
                                            const std::string &table)
{
  std::vector<std::string> created= dependent_tables(con, db, table);
  std::set<std::string> changed(created.begin(), created.end());
  created.push_back(table);
  /* DuckDB notes a FOREIGN KEY in the parent too */
  for (const auto &name : created)
    if (const auto info= definition(con, db, name))
      for_each_key(*info, true, [&](const duckdb::ForeignKeyConstraint &key) {
        changed.insert(text(key.info.table));
      });
  changed.erase(table);
  return {changed.begin(), changed.end()};
}

std::vector<std::string> foreign_key_columns(duckdb::Connection &con,
                                             const std::string &db,
                                             const std::string &table,
                                             bool as_child)
{
  std::vector<std::string> columns;
  const auto info= definition(con, db, table);
  if (info)
    for_each_key(*info, as_child, [&](const duckdb::ForeignKeyConstraint &key) {
      for (const auto &column : as_child ? key.fk_columns : key.pk_columns)
        columns.push_back(text(column));
    });
  return columns;
}

static std::string new_name(const NewNames &names, const std::string &column)
{
  const auto found= names.find(duckdb::StringUtil::Lower(column));
  return found == names.end() ? column : found->second;
}

static std::string hex(const std::string &name)
{
  static const char digits[]= "0123456789abcdef";
  std::string out;
  for (const unsigned char c : name)
  {
    out+= digits[c >> 4];
    out+= digits[c & 15];
  }
  return out;
}

static std::string unhex(const std::string &digits)
{
  std::string out;
  for (size_t i= 0; i + 1 < digits.size(); i+= 2)
    out+= (char) std::stoi(digits.substr(i, 2), nullptr, 16);
  return out;
}

static std::string hex_list(const duckdb::vector<duckdb::Identifier> &names,
                            const NewNames &new_names)
{
  std::string out;
  for (const auto &name : names)
    out+= (out.empty() ? "" : ",") + hex(new_name(new_names, text(name)));
  return out;
}

static duckdb::vector<duckdb::Identifier> unhex_list(const std::string &list)
{
  duckdb::vector<duckdb::Identifier> names;
  for (const auto &digits : duckdb::StringUtil::Split(list, ','))
    names.emplace_back(unhex(digits));
  return names;
}

void note_foreign_keys(duckdb::Connection &con, const std::string &db,
                       const std::string &table, const std::string &copy,
                       const NewNames &new_names)
{
  std::string note= NOTE;
  const auto info= definition(con, db, table);
  if (!info)
    return;
  for_each_key(*info, true, [&](const duckdb::ForeignKeyConstraint &key) {
    note+= "k " + hex(text(key.info.table)) + " " +
           hex_list(key.fk_columns, new_names) + " " +
           hex_list(key.pk_columns, {}) + ";";
  });
  for (const auto &name : new_names)
    note+= "c " + hex(name.first) + " " + hex(name.second) + ";";
  run(con, "COMMENT ON TABLE " + quoted(db, copy) + " IS '" + note + "'");
}

static std::string note_of(const duckdb::CreateTableInfo &info)
{
  const std::string comment=
      info.comment.IsNull() ? "" : info.comment.ToString();
  return duckdb::StringUtil::StartsWith(comment, NOTE)
             ? comment.substr(NOTE.size())
             : "";
}

bool has_noted_foreign_keys(duckdb::Connection &con, const std::string &db,
                            const std::string &copy)
{
  const auto info= definition(con, db, copy);
  return info && !info->comment.IsNull() &&
         duckdb::StringUtil::StartsWith(info->comment.ToString(), NOTE);
}

static void add_key(duckdb::CreateTableInfo &info, const std::string &db,
                    const duckdb::vector<duckdb::Identifier> &columns,
                    const duckdb::Identifier &parent,
                    const duckdb::vector<duckdb::Identifier> &parent_columns)
{
  duckdb::ForeignKeyInfo key;
  key.type= duckdb::ForeignKeyType::FK_TYPE_FOREIGN_KEY_TABLE;
  key.schema= duckdb::Identifier(db);
  key.table= parent;
  info.constraints.push_back(duckdb::make_uniq<duckdb::ForeignKeyConstraint>(
      parent_columns, columns, std::move(key)));
}

static void forget_keys(duckdb::CreateTableInfo &info)
{
  auto &constraints= info.constraints;
  constraints.erase(
      std::remove_if(constraints.begin(), constraints.end(),
                     [](const auto &constraint) {
                       return constraint->type ==
                              duckdb::ConstraintType::FOREIGN_KEY;
                     }),
      constraints.end());
}

std::string key_index(duckdb::Connection &con, const std::string &db,
                      const std::string &table)
{
  std::string exprs;
  auto &context= *con.context;
  context.RunFunctionInTransaction([&]() {
    const std::string name= pk_index_name(table);
    auto entry= duckdb::Catalog::GetEntry(
        context,
        duckdb::EntryLookupInfo(
            duckdb::CatalogType::INDEX_ENTRY,
            duckdb::QualifiedName(
                duckdb::DatabaseManager::GetDefaultDatabase(context),
                duckdb::Identifier(db), duckdb::Identifier(name))),
        duckdb::OnEntryNotFound::RETURN_NULL);
    if (entry && entry->name.GetIdentifierName() == name &&
        !entry->comment.IsNull())
      exprs= entry->comment.ToString();
  });
  return exprs;
}

bool has_primary_key(duckdb::Connection &con, const std::string &db,
                     const std::string &table)
{
  bool found= false;
  auto &context= *con.context;
  context.RunFunctionInTransaction([&]() {
    const auto entry= duckdb::Catalog::GetEntry<duckdb::TableCatalogEntry>(
        context,
        duckdb::QualifiedName(duckdb::Identifier::InvalidCatalog(),
                              duckdb::Identifier(db),
                              duckdb::Identifier(table)),
        duckdb::OnEntryNotFound::RETURN_NULL);
    found= entry && entry->HasPrimaryKey();
  });
  return found;
}

static void create_with_rows(duckdb::Connection &con, const std::string &db,
                             const std::string &table,
                             const duckdb::CreateTableInfo &info,
                             const std::string &index, const std::string &rows)
{
  run(con, "CREATE TABLE " + quoted(db, table) +
               duckdb::TableCatalogEntry::ColumnsToSQL(info.columns,
                                                       info.constraints));
  std::string columns;
  for (const auto &column : info.columns.Logical())
    if (!column.Generated())
      columns+= (columns.empty() ? "" : ",") +
                quote_duckdb_identifier(text(column.Name()));
  run(con, "INSERT INTO " + quoted(db, table) + " (" + columns + ") SELECT " +
               columns + " FROM " + rows);
  if (!index.empty())
    run(con, pk_index_create_stmt(db, table, index));
}

void replace_table(duckdb::Connection &con, const std::string &db,
                   const std::string &table, const std::string &copy)
{
  struct Dependent
  {
    std::string name, index, saved_rows;
    duckdb::unique_ptr<duckdb::CreateTableInfo> info;
  };
  auto info= definition(con, db, copy);
  if (!info)
    throw duckdb::CatalogException("there is no table %s", quoted(db, copy));
  const std::string note= note_of(*info), index= key_index(con, db, copy);

  std::vector<Dependent> dependents;
  for (const auto &name : dependent_tables(con, db, table))
    dependents.push_back({name, key_index(con, db, name),
                          "temp." + quote_duckdb_identifier(
                                        SAVED_ROWS +
                                        std::to_string(dependents.size())),
                          definition(con, db, name)});
  for (const auto &dependent : dependents)
  {
    run(con, "CREATE TEMP TABLE " + dependent.saved_rows + " AS SELECT * FROM " +
                 quoted(db, dependent.name));
    run(con, "DROP TABLE " + quoted(db, dependent.name));
  }
  run(con, "DROP TABLE IF EXISTS " + quoted(db, table));

  NewNames new_names;
  bool is_child= false;
  forget_keys(*info);
  for (const auto &line : duckdb::StringUtil::Split(note, ';'))
  {
    const auto words= duckdb::StringUtil::Split(line, ' ');
    if (words.size() == 3 && words[0] == "c")
      new_names[unhex(words[1])]= unhex(words[2]);
    if (words.size() != 4 || words[0] != "k")
      continue;
    is_child= true;
    add_key(*info, db, unhex_list(words[2]), duckdb::Identifier(unhex(words[1])),
            unhex_list(words[3]));
  }
  if (is_child)
  {
    create_with_rows(con, db, table, *info, index, quoted(db, copy));
    run(con, "DROP TABLE " + quoted(db, copy));
  }
  else
  {
    if (!index.empty())
      run(con, pk_index_drop_stmt(db, copy));
    run(con, "COMMENT ON TABLE " + quoted(db, copy) + " IS NULL");
    run(con, "ALTER TABLE " + quoted(db, copy) + " RENAME TO " +
                 quote_duckdb_identifier(table));
    if (!index.empty())
      run(con, pk_index_create_stmt(db, table, index));
  }

  for (auto dependent= dependents.rbegin(); dependent != dependents.rend();
       ++dependent)
  {
    const auto old= dependent->info->Copy();
    forget_keys(*dependent->info);
    for_each_key(old->Cast<duckdb::CreateTableInfo>(), true,
                 [&](const duckdb::ForeignKeyConstraint &key) {
                   auto columns= key.pk_columns;
                   if (duckdb::StringUtil::CIEquals(text(key.info.table), table))
                     for (auto &column : columns)
                       column= duckdb::Identifier(
                           new_name(new_names, text(column)));
                   add_key(*dependent->info, db, key.fk_columns,
                           key.info.table, columns);
                 });
    create_with_rows(con, db, dependent->name, *dependent->info,
                     dependent->index, dependent->saved_rows);
    run(con, "DROP TABLE " + dependent->saved_rows);
  }
}

} // namespace myduck
