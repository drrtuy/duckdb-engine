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

#include <my_global.h>

#include "duckdb_mariadb_integer.h"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/scalar_function_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/types/hugeint.hpp"
#include "duckdb/common/vector_operations/binary_executor.hpp"
#include "duckdb/common/vector_operations/unary_executor.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"

#include <cmath>

namespace myduck
{

using duckdb::hugeint_t;
using duckdb::LogicalType;
using duckdb::LogicalTypeId;

static void add_overloads(duckdb::Catalog &catalog,
                          duckdb::CatalogTransaction transaction,
                          duckdb::ScalarFunctionSet set)
{
  duckdb::CreateScalarFunctionInfo info(std::move(set));
  info.on_conflict= duckdb::OnCreateConflict::ALTER_ON_CONFLICT;
  catalog.CreateFunction(transaction, info);
}

/* ----------------------------------------------------------------
   Arithmetic
   ---------------------------------------------------------------- */

template <LogicalTypeId TYPE>
static void resolve_as(duckdb::ResolveScalarFunctionTypesInput &input)
{
  for (auto &argument : input.GetBoundFunction().GetArguments())
    argument= LogicalType(TYPE);
}

static void negate_unsigned_func(duckdb::DataChunk &args,
                                 duckdb::ExpressionState &,
                                 duckdb::Vector &result)
{
  duckdb::UnaryExecutor::Execute<uint64_t, hugeint_t>(
      args.data[0], result, args.size(),
      [](uint64_t value) { return -hugeint_t(0, value); });
}

/* Gives smaller types DuckDB's own function for BIGINT or DOUBLE */
template <LogicalTypeId TYPE>
static void calculate_as(duckdb::Catalog &catalog,
                         duckdb::CatalogTransaction transaction,
                         const char *name,
                         const std::vector<LogicalType> &smaller_types)
{
  auto &schema=
      catalog.GetSchema(transaction, duckdb::Identifier(DEFAULT_SCHEMA));
  auto entry= schema.GetEntry(transaction,
                              duckdb::CatalogType::SCALAR_FUNCTION_ENTRY,
                              duckdb::Identifier(name));
  if (!entry)
    throw duckdb::InternalException("function %s is missing", name);
  duckdb::ScalarFunctionSet set{duckdb::Identifier(name)};
  for (auto &function :
       entry->Cast<duckdb::ScalarFunctionCatalogEntry>().functions.functions)
  {
    const auto &signature= function->GetSignature();
    const auto count= signature.GetParameterCount();
    bool matches= count > 0;
    for (duckdb::idx_t i= 0; i < count; i++)
      matches&= signature.GetParameter(i).GetType().id() == TYPE;
    if (!matches)
      continue;
    for (const auto &type : smaller_types)
    {
      duckdb::ScalarFunction overload= *function;
      for (duckdb::idx_t i= 0; i < count; i++)
        overload.GetSignature().GetParameter(i).SetType(type);
      overload.SetResolveTypesCallback(resolve_as<TYPE>);
      set.AddFunction(std::move(overload));
    }
  }
  if (set.functions.empty())
    throw duckdb::InternalException("function %s has changed", name);
  if (TYPE == LogicalTypeId::BIGINT && !strcmp(name, "-"))
    set.AddFunction(duckdb::ScalarFunction({LogicalType::UBIGINT},
                                           LogicalType::HUGEINT,
                                           negate_unsigned_func));
  add_overloads(catalog, transaction, std::move(set));
}

/* ----------------------------------------------------------------
   Bit operators
   ---------------------------------------------------------------- */

template <class T>
static uint64_t bits(T value)
{
  return static_cast<uint64_t>(value);
}

static uint64_t bits(hugeint_t value)
{
  if (value < hugeint_t(INT64_MIN) || value > hugeint_t(0, UINT64_MAX))
    throw duckdb::OutOfRangeException(
        "Bit operators need operands of 64 bits");
  return value.lower;
}

static uint64_t bit_and(uint64_t a, uint64_t b) { return a & b; }
static uint64_t bit_or(uint64_t a, uint64_t b) { return a | b; }
static uint64_t shift_left(uint64_t a, uint64_t b)
{
  return b < 64 ? a << b : 0;
}
static uint64_t shift_right(uint64_t a, uint64_t b)
{
  return b < 64 ? a >> b : 0;
}
static uint64_t bit_not(uint64_t a) { return ~a; }
static uint64_t bit_count(uint64_t a)
{
  uint64_t count= 0;
  for (; a; a&= a - 1)
    count++;
  return count;
}

template <class T, uint64_t (*OPERATOR)(uint64_t, uint64_t)>
static void binary_func(duckdb::DataChunk &args, duckdb::ExpressionState &,
                        duckdb::Vector &result)
{
  duckdb::BinaryExecutor::Execute<T, T, uint64_t>(
      args.data[0], args.data[1], result, args.size(),
      [](T a, T b) { return OPERATOR(bits(a), bits(b)); });
}

template <class T, uint64_t (*OPERATOR)(uint64_t)>
static void unary_func(duckdb::DataChunk &args, duckdb::ExpressionState &,
                       duckdb::Vector &result)
{
  duckdb::UnaryExecutor::Execute<T, uint64_t>(
      args.data[0], result, args.size(),
      [](T a) { return OPERATOR(bits(a)); });
}

template <class VISITOR>
static void for_each_integer(VISITOR visitor)
{
  visitor(LogicalType::TINYINT, int8_t());
  visitor(LogicalType::SMALLINT, int16_t());
  visitor(LogicalType::INTEGER, int32_t());
  visitor(LogicalType::BIGINT, int64_t());
  visitor(LogicalType::UTINYINT, uint8_t());
  visitor(LogicalType::USMALLINT, uint16_t());
  visitor(LogicalType::UINTEGER, uint32_t());
  visitor(LogicalType::UBIGINT, uint64_t());
  visitor(LogicalType::HUGEINT, hugeint_t());
}

template <uint64_t (*OPERATOR)(uint64_t, uint64_t)>
static duckdb::ScalarFunctionSet binary_operator(const char *name)
{
  duckdb::ScalarFunctionSet set{duckdb::Identifier(name)};
  for_each_integer([&](LogicalType type, auto value) {
    duckdb::ScalarFunction function({type, type}, LogicalType::UBIGINT,
                                    binary_func<decltype(value), OPERATOR>);
    if (type.id() == duckdb::LogicalTypeId::HUGEINT)
      function.SetFallible();
    set.AddFunction(std::move(function));
  });
  return set;
}

template <uint64_t (*OPERATOR)(uint64_t)>
static duckdb::ScalarFunctionSet unary_operator(const char *name)
{
  duckdb::ScalarFunctionSet set{duckdb::Identifier(name)};
  for_each_integer([&](LogicalType type, auto value) {
    duckdb::ScalarFunction function({type}, LogicalType::UBIGINT,
                                    unary_func<decltype(value), OPERATOR>);
    if (type.id() == duckdb::LogicalTypeId::HUGEINT)
      function.SetFallible();
    set.AddFunction(std::move(function));
  });
  return set;
}

void throw_out_of_range(const std::string &message)
{
  throw duckdb::ParameterNotAllowedException(message);
}

static uint64_t same_bits(uint64_t a) { return a; }

template <class T>
static void unsigned_func(duckdb::DataChunk &args, duckdb::ExpressionState &,
                          duckdb::Vector &result)
{
  duckdb::UnaryExecutor::Execute<T, T>(
      args.data[0], result, args.size(), [](T value) {
        if (value < T(0))
          throw_out_of_range("BIGINT UNSIGNED value is out of range");
        return value;
      });
}

/* pow() and exp() */
static double finite(double value, const char *name)
{
  if (!std::isfinite(value))
    throw_out_of_range("DOUBLE value is out of range in '" + std::string(name) +
                       "'");
  return value;
}

static void pow_func(duckdb::DataChunk &args, duckdb::ExpressionState &,
                     duckdb::Vector &result)
{
  duckdb::BinaryExecutor::Execute<double, double, double>(
      args.data[0], args.data[1], result, args.size(),
      [](double a, double b) { return finite(std::pow(a, b), "pow()"); });
}

static void exp_func(duckdb::DataChunk &args, duckdb::ExpressionState &,
                     duckdb::Vector &result)
{
  duckdb::UnaryExecutor::Execute<double, double>(
      args.data[0], result, args.size(),
      [](double a) { return finite(std::exp(a), "exp()"); });
}

static void add_function(duckdb::Catalog &catalog,
                         duckdb::CatalogTransaction transaction,
                         const char *name, duckdb::ScalarFunction function)
{
  duckdb::ScalarFunctionSet set{duckdb::Identifier(name)};
  set.AddFunction(std::move(function));
  set.SetFallible();
  add_overloads(catalog, transaction, std::move(set));
}

void register_mariadb_integer_functions(duckdb::DatabaseInstance &db)
{
  auto &catalog= duckdb::Catalog::GetSystemCatalog(db);
  auto transaction= duckdb::CatalogTransaction::GetSystemTransaction(db);
  for (auto name : {"+", "-", "*", "abs"})
    calculate_as<LogicalTypeId::BIGINT>(
        catalog, transaction, name,
        {LogicalType::TINYINT, LogicalType::SMALLINT, LogicalType::INTEGER,
         LogicalType::UTINYINT, LogicalType::USMALLINT, LogicalType::UINTEGER});
  for (auto name : {"+", "-", "*", "/", "abs"})
    calculate_as<LogicalTypeId::DOUBLE>(catalog, transaction, name,
                                        {LogicalType::FLOAT});
  add_overloads(catalog, transaction, binary_operator<bit_and>("&"));
  add_overloads(catalog, transaction, binary_operator<bit_or>("|"));
  add_overloads(catalog, transaction, binary_operator<shift_left>("<<"));
  add_overloads(catalog, transaction, binary_operator<shift_right>(">>"));
  add_overloads(catalog, transaction, unary_operator<bit_not>("~"));
  add_overloads(catalog, transaction, unary_operator<bit_count>("bit_count"));
  add_overloads(catalog, transaction, unary_operator<same_bits>("mariadb_bits"));
  const auto DOUBLE= LogicalType::DOUBLE, BIGINT= LogicalType::BIGINT,
             HUGEINT= LogicalType::HUGEINT;
  add_function(catalog, transaction, MARIADB_UNSIGNED,
               duckdb::ScalarFunction({BIGINT}, BIGINT, unsigned_func<int64_t>));
  add_function(catalog, transaction, MARIADB_UNSIGNED,
               duckdb::ScalarFunction({HUGEINT}, HUGEINT,
                                      unsigned_func<hugeint_t>));
  for (const char *name : {"pow", "power"})
    add_function(catalog, transaction, name,
                 duckdb::ScalarFunction({DOUBLE, DOUBLE}, DOUBLE, pow_func));
  add_function(catalog, transaction, "exp",
               duckdb::ScalarFunction({DOUBLE}, DOUBLE, exp_func));
}

} // namespace myduck
