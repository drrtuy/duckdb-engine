#include <my_global.h>
#include "sql_class.h"
#undef UNKNOWN

#include "duckdb_autoinc.h"
#include "ddl_convertor.h"

#include "duckdb.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/sequence_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parser/expression/function_expression.hpp"

namespace myduck
{

static duckdb::QualifiedName entry_name(const std::string &schema_name,
                                        const std::string &name)
{
  return duckdb::QualifiedName(duckdb::Identifier::InvalidCatalog(),
                               duckdb::Identifier(schema_name),
                               duckdb::Identifier(name));
}

static std::string nextval_sequence(const duckdb::ParsedExpression &expr)
{
  if (expr.GetExpressionClass() != duckdb::ExpressionClass::FUNCTION)
    return "";
  const auto &function= expr.Cast<duckdb::FunctionExpression>();
  if (!duckdb::StringUtil::CIEquals(
          function.FunctionName().GetIdentifierName(), "nextval") ||
      function.GetArguments().size() != 1)
    return "";

  const std::string literal= function.GetArguments()[0].GetExpression().ToString();
  if (literal.size() < 2 || literal.front() != '\'' || literal.back() != '\'')
    return "";
  const std::string qualified= duckdb::StringUtil::Replace(
      literal.substr(1, literal.size() - 2), "''", "'");
  return duckdb::QualifiedName::Parse(qualified).Name().GetIdentifierName();
}

static std::string table_sequence(const duckdb::TableCatalogEntry &table)
{
  const std::string prefix= autoinc_sequence_name("");
  for (const auto &column : table.GetColumns().Logical())
  {
    if (column.Generated() || !column.HasDefaultValue())
      continue;
    std::string sequence= nextval_sequence(column.DefaultValue());
    if (duckdb::StringUtil::StartsWith(sequence, prefix))
      return sequence;
  }
  return "";
}

static bool sequence_exists(duckdb::ClientContext &context,
                            const std::string &schema_name,
                            const std::string &sequence)
{
  return duckdb::Catalog::GetEntry<duckdb::SequenceCatalogEntry>(
             context, entry_name(schema_name, sequence),
             duckdb::OnEntryNotFound::RETURN_NULL) != nullptr;
}

static bool sequence_in_use(duckdb::ClientContext &context,
                            const std::string &schema_name,
                            const std::string &sequence)
{
  auto schema= duckdb::Catalog::GetSchema(
      context, duckdb::DatabaseManager::GetDefaultDatabase(context),
      duckdb::Identifier(schema_name), duckdb::OnEntryNotFound::RETURN_NULL);
  if (!schema)
    return false;

  bool used= false;
  schema->Scan(context, duckdb::CatalogType::TABLE_ENTRY,
               [&](duckdb::CatalogEntry &entry) {
                 if (!used && entry.type == duckdb::CatalogType::TABLE_ENTRY)
                   used= duckdb::StringUtil::CIEquals(
                       table_sequence(entry.Cast<duckdb::TableCatalogEntry>()),
                       sequence);
               });
  return used;
}

static std::string sequence_of(duckdb::ClientContext &context,
                               const std::string &schema_name,
                               const std::string &table_name,
                               const duckdb::TableCatalogEntry &table)
{
  std::string sequence= table_sequence(table);
  if (!sequence.empty())
    return sequence;
  sequence= autoinc_sequence_name(table_name);
  if (sequence_exists(context, schema_name, sequence) &&
      !sequence_in_use(context, schema_name, sequence))
    return sequence;
  return "";
}

std::string find_autoinc_sequence(duckdb::Connection &con,
                                  const std::string &schema_name,
                                  const std::string &table_name)
{
  std::string sequence;
  auto &context= *con.context;
  context.RunFunctionInTransaction([&]() {
    auto table= duckdb::Catalog::GetEntry<duckdb::TableCatalogEntry>(
        context, entry_name(schema_name, table_name),
        duckdb::OnEntryNotFound::RETURN_NULL);
    if (table)
      sequence= sequence_of(context, schema_name, table_name, *table);
  });
  return sequence;
}

std::string current_autoinc_sequence(duckdb::Connection &con,
                                     const std::string &schema_name,
                                     const std::string &table_name)
{
  std::string sequence;
  auto &context= *con.context;
  context.RunFunctionInTransaction([&]() {
    auto table= duckdb::Catalog::GetEntry<duckdb::TableCatalogEntry>(
        context, entry_name(schema_name, table_name),
        duckdb::OnEntryNotFound::RETURN_NULL);
    if (table && !table->HasParent())
      sequence= sequence_of(context, schema_name, table_name, *table);
  });
  return sequence;
}

std::string choose_autoinc_sequence(duckdb::Connection &con,
                                    const std::string &schema_name,
                                    const std::string &table_name,
                                    const std::string &lasting_name,
                                    bool *replace)
{
  const std::string base= autoinc_sequence_name(lasting_name);
  std::string sequence= base;
  auto &context= *con.context;
  context.RunFunctionInTransaction([&]() {
    auto table= duckdb::Catalog::GetEntry<duckdb::TableCatalogEntry>(
        context, entry_name(schema_name, table_name),
        duckdb::OnEntryNotFound::RETURN_NULL);
    *replace= !table;
    if (table)
    {
      const std::string own=
          sequence_of(context, schema_name, table_name, *table);
      if (!own.empty())
        sequence= own;
      return;
    }
    for (ulonglong suffix= 2;
         sequence_exists(context, schema_name, sequence) &&
         sequence_in_use(context, schema_name, sequence);
         suffix++)
      sequence= base + "_" + std::to_string(suffix);
  });
  return sequence;
}

std::string drop_autoinc_sequences_query(duckdb::Connection &con,
                                         const std::string &schema_name,
                                         const std::string &table_name,
                                         const std::string &owned_sequence)
{
  std::string query;
  const std::string base= autoinc_sequence_name(table_name);
  auto &context= *con.context;
  context.RunFunctionInTransaction([&]() {
    auto append= [&](const std::string &sequence) {
      if (sequence_exists(context, schema_name, sequence) &&
          !sequence_in_use(context, schema_name, sequence))
        query+= "DROP SEQUENCE IF EXISTS " +
                quote_duckdb_identifier(schema_name) + "." +
                quote_duckdb_identifier(sequence) + ";";
    };
    if (!owned_sequence.empty())
      append(owned_sequence);
    if (!duckdb::StringUtil::CIEquals(owned_sequence, base))
      append(base);
  });
  return query;
}

} // namespace myduck
