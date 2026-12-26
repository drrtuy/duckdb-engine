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

#define MYSQL_SERVER 1

#include <my_global.h>
#include <cmath>
#include "sql_class.h"
#include "item_strfunc.h"
#include "sql_time.h"
#include "tztime.h"
#include "my_decimal.h"
#include "mariadb_compat.h"

#undef UNKNOWN

#include "duckdb_direct_dml.h"

#include "duckdb.hpp"
#include "duckdb/common/vector_operations/unary_executor.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/vector_operations/ternary_executor.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"

#include "dml_convertor.h"
#include "duckdb_foreign_key.h"
#include "duckdb_mariadb_collation.h"
#include "duckdb_mariadb_round.h"
#include "mariadb_checks.h"
#include "mariadb_statement.h"
#include "duckdb_types.h"

namespace myduck
{

static const char TEXT_COMPARE[]= "__mariadb_text_compare";
static const char TEXT_LIKE[]= "__mariadb_text_like";

/* DuckDB looks up numbers in a list; other values become a chain of ORs */
static const size_t MAX_LIST= 1000, MAX_NUMBERS= 100000;

static CHARSET_INFO *collation_of(duckdb::Vector &ids)
{
  const auto id= ids.GetValue(0).GetValue<int32_t>();
  CHARSET_INFO *cs= get_charset((uint) id, MYF(0));
  if (!cs)
    throw duckdb::InvalidInputException("unknown collation");
  return cs;
}

static void text_compare(duckdb::DataChunk &args, duckdb::ExpressionState &,
                         duckdb::Vector &result)
{
  CHARSET_INFO *cs= collation_of(args.data[2]);
  duckdb::BinaryExecutor::Execute<duckdb::string_t, duckdb::string_t, int32_t>(
      args.data[0], args.data[1], result, args.size(),
      [&](duckdb::string_t left, duckdb::string_t right) {
        return cs->strnncollsp((const uchar *) left.GetData(), left.GetSize(),
                               (const uchar *) right.GetData(),
                               right.GetSize());
      });
}

static void text_like(duckdb::DataChunk &args, duckdb::ExpressionState &,
                      duckdb::Vector &result)
{
  CHARSET_INFO *cs= collation_of(args.data[2]);
  const int escape= args.data[3].GetValue(0).GetValue<int32_t>();
  duckdb::BinaryExecutor::Execute<duckdb::string_t, duckdb::string_t, bool>(
      args.data[0], args.data[1], result, args.size(),
      [&](duckdb::string_t text, duckdb::string_t pattern) {
        return !cs->wildcmp(text.GetData(), text.GetData() + text.GetSize(),
                            pattern.GetData(),
                            pattern.GetData() + pattern.GetSize(), escape,
                            wild_one, wild_many);
      });
}

static const char MULTIPLE[]= "__mariadb_multiple_of";

static void multiple_of(duckdb::DataChunk &args, duckdb::ExpressionState &,
                        duckdb::Vector &result)
{
  if (args.data[1].GetVectorType() != duckdb::VectorType::CONSTANT_VECTOR)
    throw duckdb::InvalidInputException("Expected a constant divisor");
  const auto divisor= args.data[1].GetValue(0).GetValue<int32_t>();
  if (divisor <= 1)
    throw duckdb::InvalidInputException("Expected a divisor greater than one");
  const uint64_t factor= UINT64_MAX / divisor + 1;
  duckdb::UnaryExecutor::Execute<int32_t, bool>(
      args.data[0], result, args.size(),
      [factor](int32_t value) {
        return uint64_t(std::abs(int64_t(value))) * factor < factor;
      },
      duckdb::FunctionErrors::CANNOT_ERROR);
}

void register_text_comparison(duckdb::DatabaseInstance &db)
{
  using duckdb::LogicalType;
  auto &catalog= duckdb::Catalog::GetSystemCatalog(db);
  auto transaction= duckdb::CatalogTransaction::GetSystemTransaction(db);
  duckdb::ScalarFunctionSet compare(TEXT_COMPARE), like(TEXT_LIKE);
  compare.AddFunction(duckdb::ScalarFunction(
      {LogicalType::VARCHAR, LogicalType::BLOB, LogicalType::INTEGER},
      LogicalType::INTEGER, text_compare));
  like.AddFunction(duckdb::ScalarFunction(
      {LogicalType::VARCHAR, LogicalType::BLOB, LogicalType::INTEGER,
       LogicalType::INTEGER},
      LogicalType::BOOLEAN, text_like));
  duckdb::ScalarFunctionSet multiple(MULTIPLE);
  auto fn= duckdb::ScalarFunction(
      {LogicalType::INTEGER, LogicalType::INTEGER}, LogicalType::BOOLEAN,
      multiple_of);
  fn.SetFallible();
  multiple.AddFunction(std::move(fn));
  for (auto *set : {&compare, &like, &multiple})
  {
    duckdb::CreateScalarFunctionInfo info(std::move(*set));
    info.on_conflict= duckdb::OnCreateConflict::ALTER_ON_CONFLICT;
    catalog.CreateFunction(transaction, info);
  }
}

/* ----- Conditions ----- */

static const char NULL_CONDITION[]= "NULL::BOOLEAN";

static std::string column_name(const Field *field)
{
  return quote_duckdb_identifier(
      std::string(field->field_name.str, field->field_name.length));
}

static std::string column_type(const Field *field);

static bool is_integer(const Field *field)
{
  switch (field->real_type())
  {
  case MYSQL_TYPE_TINY:
  case MYSQL_TYPE_SHORT:
  case MYSQL_TYPE_INT24:
  case MYSQL_TYPE_LONG:
  case MYSQL_TYPE_LONGLONG:
    return true;
  default:
    return false;
  }
}

static bool is_short_decimal(const Field *field)
{
  return field->real_type() == MYSQL_TYPE_NEWDECIMAL &&
         static_cast<const Field_new_decimal *>(field)->precision <= 38;
}

static bool is_float(const Field *field)
{
  return field->real_type() == MYSQL_TYPE_FLOAT ||
         field->real_type() == MYSQL_TYPE_DOUBLE;
}

/** A TEXT column has the type handler of a BLOB, but a character set */
static bool is_text(const Field *field)
{
  if (!field->has_charset())
    return false;
  static const LEX_CSTRING names[]= {
      {STRING_WITH_LEN("char")},       {STRING_WITH_LEN("varchar")},
      {STRING_WITH_LEN("tinytext")},   {STRING_WITH_LEN("text")},
      {STRING_WITH_LEN("mediumtext")}, {STRING_WITH_LEN("longtext")},
      {STRING_WITH_LEN("tinyblob")},   {STRING_WITH_LEN("blob")},
      {STRING_WITH_LEN("mediumblob")}, {STRING_WITH_LEN("longblob")},
      {STRING_WITH_LEN("enum")},       {STRING_WITH_LEN("set")}};
  const Name type= field->type_handler()->name();
  return std::any_of(std::begin(names), std::end(names),
                     [&](const LEX_CSTRING &name) {
                       return type.eq(name);
                     });
}

static std::string column_type(const Field *field)
{
  return is_text(field) ? "VARCHAR" : FieldConvertor::convert_type(field);
}

/** MariaDB reads a CHAR with its trailing spaces, DuckDB has none */
static bool is_padded(const THD *thd, const Field *field)
{
  return field->real_type() == MYSQL_TYPE_STRING &&
         (thd->variables.sql_mode & MODE_PAD_CHAR_TO_FULL_LENGTH);
}

/**
  Whether evaluating the item changes the session, or its value can change
  while the statement runs. A user variable can, if a trigger or a stored
  function sets it.
*/
static bool is_unstable(const TABLE *table, Item *item,
                        bool check_division= false)
{
  if (item->type() == Item::CACHE_ITEM)
  {
    Item *original= static_cast<Item_cache *>(item)->get_example();
    return original && is_unstable(table, original, check_division);
  }
  if (item->type() == Item::COND_ITEM)
  {
    List_iterator_fast<Item> it(*static_cast<Item_cond *>(item)->argument_list());
    while (Item *part= it++)
      if (is_unstable(table, part, check_division))
        return true;
    return false;
  }
  if (item->type() != Item::FUNC_ITEM)
    return false;
  auto *function= static_cast<Item_func *>(item);
  const LEX_CSTRING name= function->func_name_cstring();
  if (check_division && (dynamic_cast<Item_func_div *>(item) ||
                         dynamic_cast<Item_func_int_div *>(item) ||
                         dynamic_cast<Item_func_mod *>(item)))
    return true;
  if (function->functype() == Item_func::SUSERVAR_FUNC ||
      std::string(name.str, name.length) == "last_insert_id")
    return true;
  if (function->functype() == Item_func::GUSERVAR_FUNC)
    return table->triggers || table->in_use->lex->uses_stored_routines();
  for (uint i= 0; i < function->argument_count(); i++)
    if (is_unstable(table, function->arguments()[i], check_division))
      return true;
  return false;
}

static bool is_constant(const TABLE *table, Item *item)
{
  return item->const_item() && !item->is_expensive() &&
         /* A parameter with IGNORE or DEFAULT */
         item->is_evaluable_expression() &&
         !is_unstable(table, item) &&
         !item->with_subquery() && !(item->used_tables() & RAND_TABLE_BIT) &&
         item->cols() == 1;
}

static Field *own_field(const TABLE *table, Item *item)
{
  item= item->real_item();
  if (item->type() != Item::FIELD_ITEM)
    return nullptr;
  Field *field= static_cast<Item_field *>(item)->field;
  return field && field->table == table && field->stored_in_db() ? field
                                                                 : nullptr;
}

static std::string blob_literal(const String &text)
{
  static const char digits[]= "0123456789ABCDEF";
  std::string literal= "'";
  for (uint i= 0; i < text.length(); i++)
  {
    const uchar c= (uchar) text.ptr()[i];
    literal+= {'\\', 'x', digits[c >> 4], digits[c & 15]};
  }
  return literal + "'::BLOB";
}

/** @return false if the number has more digits than DuckDB can compare */
static bool number_literal(Item *item, uint integer_digits, uint scale,
                           std::string &literal)
{
  if (item->cmp_type() == INT_RESULT)
  {
    const longlong value= item->val_int();
    literal= item->unsigned_flag ? std::to_string((ulonglong) value)
                                 : std::to_string(value);
    return std::max<size_t>(integer_digits, literal.size()) + scale <= 38;
  }
  my_decimal buffer;
  const my_decimal *value= item->val_decimal(&buffer);
  if (item->null_value || !value)
  {
    literal.clear();
    return true;
  }
  StringBuffer<DECIMAL_MAX_STR_LENGTH + 1> text;
  if (value->to_string_native(&text, 0, 0, 0, E_DEC_FATAL_ERROR))
    return false;
  literal.assign(text.ptr(), text.length());
  const uint value_scale= value->frac, value_digits= value->intg;
  return std::max(integer_digits, value_digits) +
                 std::max(scale, value_scale) <=
             38 &&
         value_digits + value_scale <= 38;
}

/** Notices every condition that a conversion raises, and reports none */
class ConversionWatch : public Internal_error_handler
{
public:
  explicit ConversionWatch(THD *thd)
      : m_thd(thd), m_check(thd->count_cuted_fields),
        m_cuted_fields(thd->cuted_fields), m_abort(thd->abort_on_warning)
  {
    thd->count_cuted_fields= CHECK_FIELD_WARN;
    thd->abort_on_warning= false;
    thd->push_internal_handler(this);
  }

  ~ConversionWatch() override
  {
    m_thd->pop_internal_handler();
    m_thd->count_cuted_fields= m_check;
    m_thd->cuted_fields= m_cuted_fields;
    m_thd->abort_on_warning= m_abort;
  }

  bool handle_condition(THD *, uint, const char *,
                        Sql_condition::enum_warning_level *, const char *,
                        Sql_condition **) override
  {
    raised= true;
    return true;
  }

  bool raised= false;

private:
  THD *m_thd;
  enum_check_fields m_check;
  ha_rows m_cuted_fields;
  bool m_abort;
};

/**
  In a binary collation only trailing spaces can differ between equal texts.
  DuckDB can look up this range in the index of a primary key.
*/
static std::string range_of_equal_text(const std::string &column,
                                       const String &text)
{
  std::string low(text.ptr(), text.length());
  low.erase(low.find_last_not_of(' ') + 1);
  const std::string high= low + static_cast<char>(' ' + 1);
  return column + " >= " + duckdb_string_literal(low.data(), low.size()) +
         " AND " + column + " < " +
         duckdb_string_literal(high.data(), high.size());
}

static bool is_only_key(const Field *field)
{
  const TABLE *table= field->table;
  if (table->s->primary_key == MAX_KEY || !has_weights_as_key(field))
    return false;
  const KEY &key= table->key_info[table->s->primary_key];
  return key.user_defined_key_parts == 1 && key.key_part[0].field == field;
}

struct ConditionBuilder
{
  THD *thd;
  TABLE *table;
  bool key_has_weights;

  DuckdbCondition build(Item *item);
  DuckdbCondition build_list(Item_cond *list);
  DuckdbCondition in_numbers(Field *field, Item **values, uint count,
                             bool negated);
  bool compare(Field *field, Item *value, const char *op, CHARSET_INFO *cs,
               DuckdbCondition &result);
  bool compare_constant(Field *field, Item *value, const char *op,
                        CHARSET_INFO *cs, DuckdbCondition &result);
  bool compare_time(Field *field, Item *value, const char *op,
                    DuckdbCondition &result);
  bool compare_numbers(Item *left, Item *right, const char *op,
                       DuckdbCondition &result);
};

bool ConditionBuilder::compare_time(Field *field, Item *value, const char *op,
                                    DuckdbCondition &result)
{
  /* The cached item of a DATE has lost the time that MariaDB compares */
  if (value->type() == Item::CACHE_ITEM)
    if (Item *original= static_cast<Item_cache *>(value)->get_example())
      value= original;
  const enum_field_types type= field->type();
  const Item_result value_type= value->cmp_type();
  if (value_type != STRING_RESULT &&
      (value_type != TIME_RESULT || value->field_type() == MYSQL_TYPE_TIME))
    return false;

  MYSQL_TIME time;
  if (value_type == STRING_RESULT)
  {
    StringBuffer<64> buffer;
    const String *text= value->val_str(&buffer);
    if (value->null_value || !text)
    {
      result.sql= NULL_CONDITION;
      return true;
    }
    MYSQL_TIME_STATUS status;
    if (str_to_datetime_or_date(text->ptr(), text->length(), &time, 0,
                                &status) ||
        status.warnings)
      return false;
  }
  else if (value->get_date(thd, &time,
                           Datetime::Options(date_conv_mode_t(0), thd)))
  {
    if (!value->null_value)
      return false;
    result.sql= NULL_CONDITION;
    return true;
  }
  if (!time.year || !time.month || !time.day || time.neg ||
      (time.time_type != MYSQL_TIMESTAMP_DATE &&
       time.time_type != MYSQL_TIMESTAMP_DATETIME))
    return false;

  char text[MAX_DATE_STRING_REP_LENGTH];
  if (time.time_type == MYSQL_TIMESTAMP_DATE)
    time.hour= time.minute= time.second= time.second_part= 0;
  time.time_type= MYSQL_TIMESTAMP_DATETIME;
  if (type == MYSQL_TYPE_DATE || type == MYSQL_TYPE_DATETIME)
  {
    const int length= my_datetime_to_str(&time, text, TIME_SECOND_PART_DIGITS);
    result.sql= column_name(field) + "::TIMESTAMP " + op + " TIMESTAMP '" +
                std::string(text, length) + "'";
    return true;
  }

  /*
    A local time can stand for two instants when clocks go back. Let DuckDB
    only drop the rows that are more than a day away.
  */
  uint error= 0;
  const my_time_t seconds=
      thd->variables.time_zone->TIME_to_gmt_sec(&time, &error);
  if (error || !seconds)
    return false;
  auto instant= [&](longlong offset) {
    return "to_timestamp(" + std::to_string((longlong) seconds + offset) + ")";
  };
  const std::string column= column_name(field);
  const std::string after= column + " > " + instant(-86400),
                    before= column + " < " + instant(86400);
  result.exact= false;
  switch (op[0])
  {
  case '<':
    if (op[1] == '>')
      return false;
    result.sql= before;
    return true;
  case '>':
    result.sql= after;
    return true;
  default:
    result.sql= "(" + after + " AND " + before + ")";
    return true;
  }
}

bool ConditionBuilder::compare(Field *field, Item *value, const char *op,
                               CHARSET_INFO *cs, DuckdbCondition &result)
{
  if (!is_constant(table, value))
    return false;
  ConversionWatch watch(thd);
  return compare_constant(field, value, op, cs, result) && !watch.raised;
}

/** The literal of a number that DuckDB compares exactly with the column */
static bool comparable_number(const Field *field, Item *value,
                              std::string &literal)
{
  const Item_result type= value->cmp_type();
  if (type != INT_RESULT && type != DECIMAL_RESULT)
    return false;
  uint digits= 20, scale= 0;
  if (!is_integer(field))
  {
    scale= field->decimals();
    digits= static_cast<const Field_new_decimal *>(field)->precision - scale;
  }
  if (!number_literal(value, digits, scale, literal))
    return false;
  if (value->null_value)
    literal= "NULL";
  return true;
}

bool ConditionBuilder::compare_constant(Field *field, Item *value,
                                        const char *op, CHARSET_INFO *cs,
                                        DuckdbCondition &result)
{
  const std::string column= column_name(field);
  const Item_result type= value->cmp_type();

  if (is_integer(field) || is_short_decimal(field))
  {
    std::string literal;
    if (!comparable_number(field, value, literal))
      return false;
    result.sql= value->null_value ? NULL_CONDITION
                                  : column + " " + op + " " + literal;
    return true;
  }
  if (is_float(field))
  {
    /* FLOAT(M,D) is compared with a tolerance */
    if (field->decimals() < NOT_FIXED_DEC)
      return false;
    if (type != INT_RESULT && type != DECIMAL_RESULT && type != REAL_RESULT)
      return false;
    const double number= value->val_real();
    char literal[64];
    snprintf(literal, sizeof(literal), "'%.17g'::DOUBLE", number);
    result.sql= value->null_value
                    ? NULL_CONDITION
                    : column + "::DOUBLE " + op + " " + literal;
    return true;
  }
  switch (field->type())
  {
  case MYSQL_TYPE_DATE:
  case MYSQL_TYPE_DATETIME:
  case MYSQL_TYPE_TIMESTAMP:
    return compare_time(field, value, op, result);
  default:
    break;
  }
  if (!is_text(field) || type != STRING_RESULT || !cs || cs->mbminlen != 1 ||
      is_padded(thd, field))
    return false;
  StringBuffer<STRING_BUFFER_USUAL_SIZE> buffer;
  const String *text= value->val_str(&buffer);
  if (value->null_value || !text)
  {
    result.sql= NULL_CONDITION;
    return true;
  }
  if (!text->is_ascii() && !my_charset_same(text->charset(), field->charset()))
    return false;
  result.sql= std::string(TEXT_COMPARE) + "(" + column + "," +
              blob_literal(*text) + "," + std::to_string(cs->number) + ") " +
              op + " 0";
  if (op[0] == '=' && cs == field->charset() &&
      !memchr(text->ptr(), 0, text->length()) &&
      duckdb::Value::StringIsValid(text->ptr(), text->length()))
  {
    /*
      These can use the index of the primary key. DuckDB does not use it if
      the column alone has another condition, too.
    */
    if (cs->state & MY_CS_BINSORT)
      result.sql= "(" + range_of_equal_text(column, *text) + " AND " +
                  (hides_row_id(field->table) ? result.sql
                                              : "(" + result.sql +
                                                    " OR rowid < 0)") +
                  ")";
    else if (key_has_weights && is_only_key(field))
      result.sql= weights_of(column, field) + " = " +
                  weights_of(duckdb_string_literal(text->ptr(), text->length()),
                             field);
  }
  return true;
}

DuckdbCondition ConditionBuilder::in_numbers(Field *field, Item **values,
                                             uint count, bool negated)
{
  const DuckdbCondition unknown{"", false};
  if (count > MAX_NUMBERS)
    return unknown;
  DuckdbCondition result;
  result.sql= column_name(field) + (negated ? " NOT IN (" : " IN (");
  /* DuckDB converts the column and all values to one type */
  size_t scale= 0, digits= 20;
  bool has_long_integer= false;
  if (!is_integer(field))
  {
    scale= field->decimals();
    digits= std::max<size_t>(
        digits, static_cast<Field_new_decimal *>(field)->precision - scale);
  }
  ConversionWatch watch(thd);
  for (uint i= 0; i < count; i++)
  {
    std::string literal;
    if (!is_constant(table, values[i]) ||
        !comparable_number(field, values[i], literal))
      return unknown;
    const size_t point= literal.find('.');
    if (point == std::string::npos)
      has_long_integer|= literal.size() > 18;
    else
      scale= std::max(scale, literal.size() - point - 1);
    digits= std::max(digits, std::min(point, literal.size()));
    result.sql+= (i ? "," : "") + literal;
  }
  result.sql+= ")";
  return watch.raised || digits + scale > 38 || (scale && has_long_integer)
             ? unknown
             : result;
}

DuckdbCondition ConditionBuilder::build_list(Item_cond *list)
{
  const bool is_and= list->functype() == Item_func::COND_AND_FUNC;
  DuckdbCondition result;
  bool keep_order= false;
  List_iterator_fast<Item> it(*list->argument_list());
  while (Item *item= it++)
  {
    if (keep_order)
    {
      auto *cmp= dynamic_cast<Item_bool_func2 *>(item);
      if (!cmp)
        break;
      const Field *key= own_field(table, cmp->arguments()[0]);
      if (!key || !(key->flags & PRI_KEY_FLAG))
        break;
    }
    const DuckdbCondition part= build(item);
    if (is_and && !part.exact &&
        is_unstable(table, item, thd->variables.sql_mode &
                                     MODE_ERROR_FOR_DIVISION_BY_ZERO))
      keep_order= true;
    result.exact&= part.exact && !part.sql.empty();
    if (part.sql.empty())
    {
      if (is_and)
        continue;
      return {"", false};
    }
    result.sql+= (result.sql.empty() ? "(" : is_and ? " AND " : " OR ") +
                 part.sql;
  }
  if (!result.sql.empty())
    result.sql+= ")";
  return result;
}

DuckdbCondition ConditionBuilder::build(Item *item)
{
  const DuckdbCondition unknown{"", false};
  if (item->type() == Item::COND_ITEM)
  {
    auto *list= static_cast<Item_cond *>(item);
    if (list->functype() == Item_func::COND_AND_FUNC ||
        list->functype() == Item_func::COND_OR_FUNC)
      return build_list(list);
    return unknown;
  }
  if (item->type() != Item::FUNC_ITEM)
  {
    DuckdbCondition result;
    return compare_numbers(item, nullptr, "<>", result) ? result : unknown;
  }

  auto *function= static_cast<Item_func *>(item);
  Item **args= function->arguments();
  DuckdbCondition result;
  CHARSET_INFO *collation= nullptr;
  const char *op= nullptr, *reversed= nullptr;
  switch (function->functype())
  {
  case Item_func::EQ_FUNC:
  case Item_func::EQUAL_FUNC:
    op= reversed= "=";
    break;
  case Item_func::NE_FUNC:
    op= reversed= "<>";
    break;
  case Item_func::LT_FUNC:
    op= "<";
    reversed= ">";
    break;
  case Item_func::LE_FUNC:
    op= "<=";
    reversed= ">=";
    break;
  case Item_func::GT_FUNC:
    op= ">";
    reversed= "<";
    break;
  case Item_func::GE_FUNC:
    op= ">=";
    reversed= "<=";
    break;
  case Item_func::ISNULL_FUNC:
  case Item_func::ISNOTNULL_FUNC:
  {
    /* MariaDB finds zero dates of a NOT NULL column with IS NULL */
    const Field *field= own_field(table, args[0]);
    if (!field || !field->real_maybe_null())
      return unknown;
    result.sql= column_name(field) +
                (function->functype() == Item_func::ISNULL_FUNC
                     ? " IS NULL"
                     : " IS NOT NULL");
    return result;
  }
  case Item_func::BETWEEN:
  {
    Field *field= own_field(table, args[0]);
    const bool negated= static_cast<Item_func_between *>(function)->negated;
    collation= static_cast<Item_bool_func *>(function)->compare_collation();
    DuckdbCondition low, high;
    if (!field ||
        args[1]->cmp_type() != args[2]->cmp_type() ||
        !compare(field, args[1], negated ? "<" : ">=",
                 collation, low) ||
        !compare(field, args[2], negated ? ">" : "<=",
                 collation, high))
      return unknown;
    result.exact= low.exact && high.exact;
    result.sql= "(" + low.sql + (negated ? " OR " : " AND ") + high.sql + ")";
    return result;
  }
  case Item_func::IN_FUNC:
  {
    Field *field= own_field(table, args[0]);
    const bool negated= static_cast<Item_func_in *>(function)->negated;
    collation= static_cast<Item_bool_func *>(function)->compare_collation();
    if (!field)
      return unknown;
    if (is_integer(field) || is_short_decimal(field))
    {
      result= in_numbers(field, args + 1, function->argument_count() - 1, negated);
      if (!result.sql.empty())
        return result;
      result= {};
    }
    if (function->argument_count() - 1 > MAX_LIST)
      return unknown;
    for (uint i= 1; i < function->argument_count(); i++)
    {
      DuckdbCondition one;
      if (args[i]->cmp_type() != args[1]->cmp_type() ||
          !compare(field, args[i], negated ? "<>" : "=",
                   collation, one))
        return unknown;
      result.exact&= one.exact;
      result.sql+=
          (result.sql.empty() ? "(" : negated ? " AND " : " OR ") + one.sql;
    }
    result.sql+= ")";
    return result;
  }
  case Item_func::LIKE_FUNC:
  {
    auto *like= static_cast<Item_func_like *>(function);
    const Field *field= own_field(table, args[0]);
    CHARSET_INFO *cs= like->compare_collation();
    if (!field || !is_text(field) || is_padded(thd, field) ||
        !is_constant(table, args[1]) ||
        args[1]->cmp_type() != STRING_RESULT || !cs || cs->mbminlen != 1)
      return unknown;
    StringBuffer<STRING_BUFFER_USUAL_SIZE> buffer;
    const String *pattern= args[1]->val_str(&buffer);
    if (args[1]->null_value || !pattern)
      return {NULL_CONDITION, true};
    if (!pattern->is_ascii() &&
        !my_charset_same(pattern->charset(), field->charset()))
      return unknown;
    result.sql= std::string(like->negated ? "NOT " : "") + TEXT_LIKE + "(" +
                column_name(field) + "," + blob_literal(*pattern) + "," +
                std::to_string(cs->number) + "," +
                std::to_string(like->escape) + ")";
    return result;
  }
  default:
    return unknown;
  }

  if (function->functype() != Item_func::EQUAL_FUNC &&
      compare_numbers(args[0], args[1], op, result))
    return result;
  collation= static_cast<Item_bool_func *>(function)->compare_collation();
  Field *field= own_field(table, args[0]);
  Item *value= args[1];
  if (!field)
  {
    field= own_field(table, args[1]);
    value= args[0];
    op= reversed;
  }
  if (!field || !compare(field, value, op, collation, result))
    return unknown;
  if (function->functype() == Item_func::EQUAL_FUNC)
    result.sql= result.sql == NULL_CONDITION
                    ? column_name(field) + " IS NULL"
                    : "coalesce(" + result.sql + ", false)";
  return result;
}

DuckdbCondition build_duckdb_condition(THD *thd, TABLE *table,
                                       Item *condition, bool key_has_weights)
{
  if (!condition)
    return {};
  return ConditionBuilder{thd, table, key_has_weights}.build(condition);
}

/* ----- Assignments ----- */

static bool depends_on(TABLE *table, Item *item, const MY_BITMAP *fields)
{
  MY_BITMAP *read_set= table->read_set, used;
  std::vector<my_bitmap_map> buffer(bitmap_buffer_size(table->s->fields) /
                                        sizeof(my_bitmap_map) +
                                    1);
  my_bitmap_init(&used, buffer.data(), table->s->fields);
  table->read_set= &used;
  walk_with_subqueries(item, &Item::register_field_in_read_map, table);
  table->read_set= read_set;
  return bitmap_is_overlapping(&used, fields);
}

/** @return true if DuckDB cannot tell the rows that violate a CHECK */
static bool find_violations(THD *thd, TABLE *table, const MY_BITMAP *fields,
                            std::string &violations)
{
  if (table->check_constraints)
    for (Virtual_column_info **check= table->check_constraints; *check;
         check++)
    {
      if (!depends_on(table, (*check)->expr, fields))
        continue;
      const DuckdbCondition condition=
          ConditionBuilder{thd, table, false}.build((*check)->expr);
      if (condition.sql.empty() || !condition.exact)
        return true;
      violations+=
          (violations.empty() ? "NOT " : " OR NOT ") + condition.sql;
    }
  return false;
}

static bool has_generated_column_on(TABLE *table, const MY_BITMAP *fields)
{
  for (Field **field= table->vfield; field && *field; field++)
    if (depends_on(table, (*field)->vcol_info->expr, fields))
      return true;
  return false;
}

/** Convert as UPDATE does. @return true if that is not possible silently */
static bool store_silently(THD *thd, Item *value, Field *field)
{
  ConversionWatch watch(thd);
  return value->save_in_field(field, false) || watch.raised;
}

/** SET column = DEFAULT, if that is a constant */
static bool is_plain_default(const Field *field, Item *value)
{
  if (value->type() != Item::DEFAULT_VALUE_ITEM)
    return false;
  Item *source= static_cast<Item_default_value *>(value)->arg;
  if (source && (source->real_item()->type() != Item::FIELD_ITEM ||
                 static_cast<Item_field *>(source->real_item())
                         ->field->field_index != field->field_index))
    return false;
  return !field->default_value && !(field->flags & NO_DEFAULT_VALUE_FLAG) &&
         !field->has_default_now_unireg_check();
}

static std::string value_literal(Field *field)
{
  String literal;
  append_field_value_to_sql(literal, field);
  return std::string(literal.ptr(), literal.length());
}

/**
  Whether a number with the scale of the column is out of its range
  @param integer_digits  no number has more digits before the point
*/
static std::string misfits_in(const Field *field, const std::string &number,
                              uint integer_digits, bool is_bigint= false)
{
  if (is_integer(field))
  {
    const uint bits= field->pack_length() * 8;
    const duckdb::hugeint_t one(1);
    const duckdb::hugeint_t top= one << duckdb::hugeint_t(
                                     field->is_unsigned() ? bits : bits - 1);
    const std::string low=
        field->is_unsigned() ? "0" : "-" + top.ToString();
    const std::string type=
        bits == 64 || integer_digits > 18 ? "HUGEINT"
        : is_bigint                       ? "BIGINT"
                                          : "DECIMAL(10,0)";
    return number + " NOT BETWEEN (" + low + ")::" + type + " AND " +
           (top - one).ToString() + "::" + type;
  }
  const auto *decimal= static_cast<const Field_new_decimal *>(field);
  const uint kept= decimal->precision - field->decimals();
  const std::string misfits=
      integer_digits <= kept
          ? "false"
          : "abs(" + number + ") >= '1" + std::string(kept, '0') +
                "'::DECIMAL(" + std::to_string(decimal->precision + 1) + "," +
                std::to_string(field->decimals()) + ")";
  return field->is_unsigned() ? "(" + misfits + " OR " + number + " < 0)"
                              : misfits;
}

/** An integer or a DECIMAL that DuckDB calculates with all its digits */
struct ExactNumber
{
  std::string sql;
  uint integer_digits= 0, scale= 0;
  bool is_integer= false;
  /** No integer is larger, whatever its sign */
  double largest= 0;
  /** The number of digits after the point depends on the row, as in IF() */
  bool scale_varies= false;
  /** The sql has this type, which is faster than a DECIMAL */
  bool is_bigint= false;
  bool is_nullable= true;

  /** How many digits it has before the point with so many after it */
  uint integer_digits_with(uint digits) const
  {
    return integer_digits + (digits < scale);
  }
  /**
    The number as a DECIMAL with more digits after the point, or fewer. DuckDB is
    slow with more than 18 digits, so this is the smallest type that holds it.
  */
  std::string as_decimal(uint digits) const
  {
    if (is_bigint && !digits)
      return sql;
    const uint width= integer_digits_with(digits) + digits;
    return sql + "::DECIMAL(" + std::to_string(std::min(std::max(width, 1U), 38U)) +
           "," + std::to_string(digits) + ")";
  }
  std::string as_decimal() const { return as_decimal(scale); }
  /** For a product, which can have more digits than a BIGINT */
  std::string as_factor() const
  {
    const uint width= std::min(std::max(integer_digits + scale, 1U), 38U);
    return sql + "::DECIMAL(" + std::to_string(width) + "," +
           std::to_string(scale) + ")";
  }
};

/**
  Translates calculations with exact numbers: columns of the row, constants,
  + - * and /, ROUND() and the choice between numbers. Everything is calculated
  with all digits and rounded where MariaDB rounds, halves away from zero.
*/
struct NumberBuilder
{
  THD *thd;
  TABLE *table;
  /** The column that gets the number, or nullptr in a condition */
  const Field *target;
  /** The columns that have a new value already, and the target */
  const MY_BITMAP *assigned;
  /** The rows where MariaDB would report an error or a warning */
  std::string misfits;

  bool build(Item *item, ExactNumber &number);

private:
  bool build_constant(Item *item, ExactNumber &number);
  bool build_field(const Field *field, ExactNumber &number);
  bool build_round(Item_func *round, ExactNumber &number);
  bool build_choice(Item_func *function, ExactNumber &number);
  bool build_case(Item_func *function, ExactNumber &number);
  bool unite(const std::vector<ExactNumber> &values, ExactNumber &number);
  bool build_integer(Item_func *function, ExactNumber &number);
  bool build_quotient(const ExactNumber &a, const ExactNumber &b,
                      Item *divisor, ExactNumber &number);
  bool uses_assigned_column(Item *condition);
};

bool NumberBuilder::build_field(const Field *field, ExactNumber &number)
{
  /* MariaDB takes the new value of a column that was assigned before */
  if (target && field != target &&
      bitmap_is_set(assigned, field->field_index))
    return false;
  number.sql= column_name(field);
  number.is_integer= is_integer(field);
  number.is_nullable= field->real_maybe_null();
  if (number.is_integer)
  {
    static const uint digits[]= {0, 3, 5, 8, 10, 0, 0, 0, 20};
    number.integer_digits= digits[field->pack_length()];
    number.largest= std::ldexp(1.0, field->pack_length() * 8 -
                                        !field->is_unsigned());
    return true;
  }
  if (!is_short_decimal(field))
    return false;
  number.scale= field->decimals();
  number.integer_digits=
      static_cast<const Field_new_decimal *>(field)->precision - number.scale;
  return true;
}

bool NumberBuilder::build_constant(Item *item, ExactNumber &number)
{
  if (item->cmp_type() != INT_RESULT && item->cmp_type() != DECIMAL_RESULT)
    return false;
  number.is_integer= item->cmp_type() == INT_RESULT;
  ConversionWatch watch(thd);
  if (!number_literal(item, 1, 0, number.sql) || item->null_value ||
      watch.raised)
    return false;
  const size_t sign= number.sql[0] == '-', point= number.sql.find('.');
  number.integer_digits= (uint) (std::min(point, number.sql.size()) - sign);
  if (point != std::string::npos)
    number.scale= (uint) (number.sql.size() - point - 1);
  number.largest= std::fabs(item->val_real());
  number.sql= "(" + number.sql + ")";
  number.is_nullable= false;
  return true;
}

bool NumberBuilder::build_round(Item_func *round, ExactNumber &number)
{
  Item **args= round->arguments();
  if (round->argument_count() != 2 || !is_constant(table, args[1]) ||
      args[1]->cmp_type() != INT_RESULT)
    return false;
  const longlong digits= args[1]->val_int();
  if (args[1]->null_value || digits < 0 || !build(args[0], number))
    return false;
  if (digits >= number.scale)
    return true;
  if (number.integer_digits + number.scale >= 38)
    return false;
  if (target && is_short_decimal(target) && digits < target->decimals())
    number.sql= "round(" + number.as_decimal() + ", " +
                std::to_string(digits) + ")";
  else
    number.sql= "(" + number.as_decimal((uint) digits) + ")";
  number.integer_digits++;
  number.scale= (uint) digits;
  number.scale_varies= number.is_bigint= false;
  return true;
}

/* Division by zero is an error or a warning, so only by a constant */
bool NumberBuilder::build_quotient(const ExactNumber &a, const ExactNumber &b,
                                   Item *divisor, ExactNumber &number)
{
  if (!is_constant(table, divisor) || divisor->val_real() == 0 ||
      a.scale_varies)
    return false;
  const uint increment= (uint) thd->variables.div_precincrement,
             digits= (uint) digits_of_quotient(a.scale, b.scale, increment);
  /* mariadb_quotient() cuts longer ones */
  if (digits > 18 || a.integer_digits + b.scale + digits > 38 ||
      a.integer_digits + a.scale > 38 || b.integer_digits + b.scale > 38)
    return false;
  number.integer_digits= a.integer_digits + b.scale;
  number.scale= digits;
  number.sql= "(" MARIADB_QUOTIENT "(" + a.as_decimal() + "," + b.as_decimal() +
              "," + std::to_string(increment) + ")::DECIMAL(" +
              std::to_string(number.integer_digits + digits) + "," +
              std::to_string(digits) + "))";
  return true;
}

bool NumberBuilder::uses_assigned_column(Item *condition)
{
  if (!target)
    return false;
  MY_BITMAP *read_set= table->read_set, used;
  std::vector<my_bitmap_map> buffer(bitmap_buffer_size(table->s->fields) /
                                        sizeof(my_bitmap_map) +
                                    1);
  my_bitmap_init(&used, buffer.data(), table->s->fields);
  table->read_set= &used;
  walk_with_subqueries(condition, &Item::register_field_in_read_map, table);
  table->read_set= read_set;
  bitmap_clear_bit(&used, target->field_index);
  return bitmap_is_overlapping(&used, assigned);
}

/** The type that has room for each of the values */
bool NumberBuilder::unite(const std::vector<ExactNumber> &values,
                          ExactNumber &number)
{
  for (const auto &value : values)
  {
    number.scale= std::max(number.scale, value.scale);
    number.integer_digits=
        std::max(number.integer_digits, value.integer_digits);
    number.largest= std::max(number.largest, value.largest);
  }
  for (const auto &value : values)
    number.scale_varies|= value.scale_varies || value.scale != number.scale;
  return number.integer_digits + number.scale <= 38;
}

/** IF() and CASE WHEN condition THEN number ... */
bool NumberBuilder::build_case(Item_func *function, ExactNumber &number)
{
  Item **args= function->arguments();
  const uint count= function->argument_count();
  /* CASE has its conditions first, then the numbers, and maybe ELSE */
  const uint conditions= !strcmp(function->func_name(), "if") ? 1 : count / 2;
  std::vector<ExactNumber> values(count - conditions);
  for (size_t i= 0; i < values.size(); i++)
    if (!build(args[conditions + i], values[i]) ||
        (number.is_integer && args[conditions + i]->unsigned_flag !=
                                  function->unsigned_flag))
      return false;
  if (!unite(values, number))
    return false;
  number.sql= "(CASE";
  for (uint i= 0; i < conditions; i++)
  {
    const DuckdbCondition condition=
        ConditionBuilder{thd, table, false}.build(args[i]);
    if (condition.sql.empty() || !condition.exact ||
        uses_assigned_column(args[i]))
      return false;
    number.sql+= " WHEN " + condition.sql + " THEN " +
                 values[i].as_decimal(number.scale);
  }
  if (values.size() > conditions)
    number.sql+= " ELSE " + values.back().as_decimal(number.scale);
  number.sql+= " END)";
  return true;
}

/** MOD(), FLOOR(), CEIL() and the parts of a DATE or DATETIME */
bool NumberBuilder::build_integer(Item_func *function, ExactNumber &number)
{
  const char *name= function->func_name();
  Item **args= function->arguments();
  number.is_integer= true;
  if (function->argument_count() == 2)
  {
    ExactNumber a, b;
    if ((strcmp(name, "%") && strcasecmp(name, "mod")) || !build(args[0], a) ||
        !build(args[1], b) || !a.is_integer || !b.is_integer ||
        !is_constant(table, args[1]) || !args[1]->val_int())
      return false;
    number.is_bigint= std::max(a.integer_digits, b.integer_digits) <= 18;
    const auto *field= own_field(table, args[0]);
    const std::string type=
        field && field->real_type() == MYSQL_TYPE_LONG && !field->is_unsigned() &&
                b.largest <= INT32_MAX && args[1]->val_int() > 0
            ? "::INTEGER" : number.is_bigint ? "::BIGINT" : "::HUGEINT";
    number.sql= "(" + a.sql + type + " % " + b.sql + type + ")";
    number.integer_digits= std::min(a.integer_digits, b.integer_digits);
    number.largest= std::min(a.largest, b.largest);
    return true;
  }
  if (function->argument_count() != 1)
    return false;
  if (!strcmp(name, "floor") || !strcmp(name, "ceiling"))
  {
    ExactNumber a;
    if (!build(args[0], a) || a.integer_digits + a.scale >= 38)
      return false;
    number= a;
    number.is_integer= function->result_type() == INT_RESULT;
    if (!a.scale)
      return true;
    number.sql= std::string(name[0] == 'f' ? "floor(" : "ceil(") +
                a.as_decimal(a.scale) + ")";
    number.is_bigint= false;
    number.integer_digits+= a.scale;
    number.largest= std::pow(10.0, number.integer_digits);
    number.scale= 0;
    number.scale_varies= false;
    return true;
  }
  const Field *field= own_field(table, args[0]);
  if (!field || (field->type() != MYSQL_TYPE_DATE &&
                 field->type() != MYSQL_TYPE_DATETIME))
    return false;
  if (target && bitmap_is_set(assigned, field->field_index))
    return false;
  for (const char *part : {"year", "month", "dayofmonth", "hour", "minute"})
    if (!strcmp(name, part))
    {
      if (field->type() == MYSQL_TYPE_DATE &&
          (!strcmp(part, "hour") || !strcmp(part, "minute")))
        return false;
      number.sql= "date_part('" +
                  std::string(!strcmp(part, "dayofmonth") ? "day" : part) +
                  "', " + column_name(field) + ")";
      /* MONTH('0000-00-00'), which is the first day of the year 0 in DuckDB */
      if (!strcmp(part, "month") || !strcmp(part, "dayofmonth"))
        number.sql= "(CASE WHEN " + column_name(field) +
                    " < DATE '0001-01-01' THEN 0 ELSE " + number.sql + " END)";
      number.integer_digits= 4;
      number.largest= 9999;
      return true;
    }
  return false;
}

/** IFNULL(), COALESCE(), GREATEST() and LEAST() */
bool NumberBuilder::build_choice(Item_func *function, ExactNumber &number)
{
  const char *name= function->func_name();
  Item **args= function->arguments();
  number.is_integer= function->result_type() == INT_RESULT;
  if (!strcmp(name, "if") || dynamic_cast<Item_func_case_searched *>(function))
    return build_case(function, number);
  std::string call;
  if (!strcmp(name, "ifnull"))
    call= "coalesce";
  for (const char *known : {"coalesce", "greatest", "least"})
    if (!strcmp(name, known))
      call= known;
  if (call.empty())
    return build_integer(function, number);
  std::vector<ExactNumber> values(function->argument_count());
  for (size_t i= 0; i < values.size(); i++)
    if (!build(args[i], values[i]) ||
        (number.is_integer &&
         args[i]->unsigned_flag != function->unsigned_flag))
      return false;
  if (!unite(values, number))
    return false;
  for (const auto &value : values)
    number.sql+= (number.sql.empty() ? call + "(" : ",") +
                 value.as_decimal(number.scale);
  number.sql+= ")";
  return true;
}

bool NumberBuilder::build(Item *item, ExactNumber &number)
{
  number= {};
  if (const Field *field= own_field(table, item))
    return build_field(field, number);
  if (is_constant(table, item))
    return build_constant(item, number);
  if (item->type() != Item::FUNC_ITEM ||
      (item->result_type() != INT_RESULT &&
       item->result_type() != DECIMAL_RESULT) ||
      item->cmp_type() != item->result_type())
    return false;
  auto *function= static_cast<Item_func *>(item);
  const char *name= function->func_name();
  Item **args= function->arguments();
  if (!strcmp(name, "round"))
    return build_round(function, number);
  if (strlen(name) != 1 || !strchr("+-*/", *name))
    return build_choice(function, number);
  ExactNumber a, b;
  if (function->argument_count() == 1)
  {
    if (*name != '-' || !build(args[0], a))
      return false;
    number= a;
    number.sql= "(-" + a.as_decimal(a.scale) + ")";
    number.is_bigint= false;
  }
  else if (function->argument_count() != 2 ||
           (*name == '-' &&
            thd->variables.sql_mode & MODE_NO_UNSIGNED_SUBTRACTION) ||
           !build(args[0], a) || !build(args[1], b))
    return false;
  else if (*name == '/')
    return build_quotient(a, b, args[1], number);
  else if (*name == '*')
  {
    number.integer_digits= a.integer_digits + b.integer_digits;
    number.scale= a.scale + b.scale;
    number.largest= a.largest * b.largest;
    if (number.integer_digits + number.scale > 38)
      return false;
    number.sql= "(" + a.as_factor() + " * " + b.as_factor() + ")";
    number.is_nullable= a.is_nullable || b.is_nullable;
  }
  else
  {
    number.integer_digits= std::max(a.integer_digits, b.integer_digits) + 1;
    number.largest= a.largest + b.largest;
    number.scale= std::max(a.scale, b.scale);
    if (number.integer_digits + number.scale > 38)
      return false;
    number.is_bigint= !number.scale && number.integer_digits <= 18;
    number.sql=
        number.is_bigint
            ? "(" + a.sql + "::BIGINT " + name + " " + b.sql + "::BIGINT)"
            : "(" + a.as_factor() + " " + name + " " + b.as_factor() + ")";
    number.is_nullable= a.is_nullable || b.is_nullable;
  }
  number.scale_varies= a.scale_varies || b.scale_varies;
  number.is_integer= item->result_type() == INT_RESULT;
  /* MariaDB calculates with BIGINT */
  if (number.is_integer && (item->unsigned_flag || number.largest > 9e18))
    misfits+= (misfits.empty() ? "" : " OR ") + number.sql + " NOT BETWEEN " +
              (item->unsigned_flag ? "0" : "-9223372036854775808") +
              " AND " +
              (item->unsigned_flag ? "18446744073709551615"
                                   : "9223372036854775807");
  return true;
}

/** column = a calculation with exact numbers, see NumberBuilder */
static bool build_number(THD *thd, TABLE *table, const MY_BITMAP *assigned,
                         const Field *field, Item *item, std::string &value,
                         std::string &misfits, bool &only_range,
                         std::string &unscaled)
{
  if (!is_integer(field) && !is_short_decimal(field))
    return false;
  NumberBuilder builder{thd, table, field, assigned, {}};
  ExactNumber number;
  if (!builder.build(item, number))
    return false;
  const uint kept= is_integer(field) ? 0 : field->decimals();
  if (number.integer_digits + (kept < number.scale) +
          std::max(number.scale, kept) >
      38)
    return false;
  value= number.as_decimal(kept);
  if (number.scale < kept)
    unscaled= number.sql;
  const auto *decimal= static_cast<const Field_new_decimal *>(field);
  const uint integer_digits= number.integer_digits_with(kept);
  if (!is_integer(field) && integer_digits > decimal->precision - kept &&
      decimal->precision > 37)
    return false;
  misfits= misfits_in(field, value, integer_digits, number.is_bigint);
  /* -0.4 is out of range, too */
  if (field->is_unsigned())
    misfits+= " OR " + number.sql + " < 0";
  if (!builder.misfits.empty())
    misfits+= " OR " + builder.misfits;
  /* An error, or 0 with a warning */
  /* What MARIADB_STORE finds itself: DuckDB has no MEDIUMINT */
  only_range= builder.misfits.empty() &&
              (field->real_maybe_null() || !number.is_nullable) &&
              field->real_type() != MYSQL_TYPE_INT24 &&
              (!field->is_unsigned() || (is_integer(field) && !number.scale));
  if (!field->real_maybe_null() && number.is_nullable)
    misfits+= " OR " + number.sql + " IS NULL";
  misfits= "(" + misfits + ")";
  return true;
}

/** A comparison of two calculations, or of one with 0 */
bool ConditionBuilder::compare_numbers(Item *left, Item *right,
                                       const char *op, DuckdbCondition &result)
{
  /* An index can find a plain column */
  if (right && ((own_field(table, left) && is_constant(table, right)) ||
                (own_field(table, right) && is_constant(table, left))))
    return false;
  NumberBuilder builder{thd, table, nullptr, nullptr, {}};
  ExactNumber a, b;
  if (!builder.build(left, a) || (right && !builder.build(right, b)))
    return false;
  if (!right)
    b.sql= "0";
  /* MariaDB compares a quotient as it shows it, with fewer digits */
  for (auto side : {std::make_pair(&a, left), std::make_pair(&b, right)})
    if (right && side.first->scale > side.second->decimals)
    {
      side.first->sql= side.first->as_decimal(side.second->decimals);
      side.first->scale= side.second->decimals;
      side.first->integer_digits++;
    }
  const uint scale= std::max(a.scale, b.scale);
  if (!builder.misfits.empty() ||
      std::max(a.integer_digits, b.integer_digits) + scale > 38)
    return false;
  if (auto *mod= dynamic_cast<Item_func_mod *>(left);
      mod && a.is_bigint && right && !strcmp(op, "=") && b.is_integer &&
      is_constant(table, right) && !b.largest)
  {
    const auto *field= own_field(table, mod->arguments()[0]);
    const auto divisor= mod->arguments()[1]->val_int();
    if (field && field->real_type() == MYSQL_TYPE_LONG &&
        !field->is_unsigned() && divisor > 1 && divisor <= INT32_MAX)
    {
      result.sql= std::string(MULTIPLE) + "(" + column_name(field) + ", " +
                  std::to_string(divisor) + ")";
      return true;
    }
  }
  if (!scale && (a.is_bigint || b.is_bigint) &&
      std::max(a.integer_digits, b.integer_digits) <= 18)
  {
    if (a.is_bigint && (!right || (b.is_integer && is_constant(table, right))))
      result.sql= "(" + a.sql + " " + op + " " + b.sql + ")";
    else
      result.sql= "(" + a.sql + "::BIGINT " + op + " " + b.sql + "::BIGINT)";
    return true;
  }
  result.sql= "(" + a.as_decimal(scale) + " " + op + " " +
              b.as_decimal(scale) + ")";
  return true;
}

static bool in_primary_key(const Field *field)
{
  const TABLE *table= field->table;
  if (table->s->primary_key == MAX_KEY)
    return false;
  const KEY &key= table->key_info[table->s->primary_key];
  for (uint i= 0; i < key.user_defined_key_parts; i++)
    if (key.key_part[i].field->field_index == field->field_index)
      return true;
  return false;
}

/**
  Whether the column gets another value.
  @param cast  CAST, or TRY_CAST for rows whose value can be a misfit
*/
static std::string differs(const Field *field, const std::string &value,
                           const char *cast)
{
  return MARIADB_DIFFERS "(" + column_name(field) + ", " + cast + "(" + value +
         " AS " + column_type(field) + "))";
}

/** A value that a query calculates, as it is stored in the column */
struct AskedValue
{
  std::string sql, misfits;
  /** The limit of MARIADB_STORE, if it finds all misfits */
  longlong limit= 0;
  /** What the query returns, if that is known already */
  const duckdb::LogicalType *type= nullptr;

  bool is_other(duckdb::LogicalTypeId id) const
  {
    return type && (type->id() != id || type->IsJSONType());
  }
};

static bool ask_for_real(const Field *field, const std::string &value,
                         AskedValue &asked)
{
  if (asked.is_other(duckdb::LogicalTypeId::DOUBLE))
    return false;
  const auto within= [&](const char *limit) {
    return "abs(" + value + ") < " + limit;
  };
  if (field->real_type() == MYSQL_TYPE_DOUBLE)
  {
    asked.sql= value;
    asked.misfits= "NOT isfinite(" + value + ")";
    return true;
  }
  if (field->real_type() == MYSQL_TYPE_FLOAT)
  {
    asked.sql= "CASE WHEN " + within("3.4e38") + " THEN " + value +
               "::FLOAT END";
    asked.misfits= "NOT (" + within("3.4e38") + ")";
    return true;
  }
  if (!is_integer(field))
  {
    /* MariaDB takes the shortest number that is this DOUBLE, as its text is */
    const auto *decimal= static_cast<const Field_new_decimal *>(field);
    const uint kept= field->decimals();
    if (decimal->precision > 37 || 16 + kept > 38)
      return false;
    asked.sql= "CASE WHEN " + within("1e15") + " THEN " + value +
               "::VARCHAR::DECIMAL(" + std::to_string(16 + kept) + "," +
               std::to_string(kept) + ") END";
    asked.misfits= "NOT (" + within("1e15") + ") OR " +
                   misfits_in(field, asked.sql, 16);
    return true;
  }
  if (field->pack_length() > 4)
    return false;
  /* MariaDB rounds halves to even here */
  asked.sql= "CASE WHEN " + within("1e15") + " THEN round_even(" + value +
             ", 0)::HUGEINT END";
  asked.misfits= "NOT (" + within("1e15") + ") OR " +
                 misfits_in(field, asked.sql, 16);
  return true;
}

/** Only the text of a number that the column holds as it is */
static bool ask_for_written_number(const Field *field, const std::string &value,
                                   AskedValue &asked)
{
  if (is_float(field) || asked.is_other(duckdb::LogicalTypeId::VARCHAR))
    return false;
  const uint kept= is_integer(field) ? 0 : field->decimals();
  if (15 + kept > 38 || (!is_integer(field) &&
                         static_cast<const Field_new_decimal *>(field)
                                 ->precision > 37))
    return false;
  const std::string is_number=
      "regexp_full_match(" + value + ", '-?[0-9]{1,15}" +
      (kept ? "(\\.[0-9]{1," + std::to_string(kept) + "})?" : "") + "')";
  asked.sql= "CASE WHEN " + is_number + " THEN " + value + "::DECIMAL(" +
             std::to_string(15 + kept) + "," + std::to_string(kept) + ") END";
  asked.misfits=
      "NOT " + is_number + " OR " + misfits_in(field, asked.sql, 15);
  return true;
}

static bool ask_for_number(const Field *field, Item *item, std::string value,
                           AskedValue &asked)
{
  const Item_result type= item->result_type();
  if (type == STRING_RESULT && item->cmp_type() == STRING_RESULT &&
      item->collation.collation != &my_charset_bin)
    return ask_for_written_number(field, value, asked);
  if (item->cmp_type() != type || (is_float(field) &&
                                   field->decimals() < NOT_FIXED_DEC))
    return false;
  if (type == REAL_RESULT)
    return ask_for_real(field, value, asked);
  if (type != INT_RESULT && type != DECIMAL_RESULT)
    return false;
  uint width= 38, scale= 0;
  if (asked.type)
  {
    duckdb::LogicalType number= *asked.type;
    if (number.id() == duckdb::LogicalTypeId::BOOLEAN)
    {
      number= duckdb::LogicalType::TINYINT;
      value+= "::TINYINT";
    }
    uint8_t digits, decimals;
    if (!number.GetDecimalProperties(digits, decimals) ||
        (!number.IsIntegral() && number.id() != duckdb::LogicalTypeId::DECIMAL))
      return false;
    width= digits;
    scale= decimals;
  }
  if (is_float(field))
  {
    asked.sql= value + "::VARCHAR::DOUBLE";
    if (field->real_type() == MYSQL_TYPE_FLOAT)
      asked.sql+= "::FLOAT";
    return true;
  }
  const uint kept= is_integer(field) ? 0 : field->decimals(),
             integer_digits= width - scale + (kept < scale);
  if (asked.type && integer_digits + kept > 38)
    return false;
  asked.sql= value + "::DECIMAL(" +
             std::to_string(std::max(std::min(integer_digits + kept, 38U), 1U)) +
             "," + std::to_string(kept) + ")";
  if (!is_integer(field) &&
      static_cast<const Field_new_decimal *>(field)->precision > 37)
    return false;
  asked.misfits= misfits_in(field, asked.sql, integer_digits);
  if (field->is_unsigned())
    asked.misfits+= " OR " + value + " < 0";
  else if (field->real_type() != MYSQL_TYPE_INT24)
    asked.limit= 1;
  return true;
}

/** The text of a number or date, which is the same in both */
static bool ask_for_printed(Item *item, const std::string &value,
                            AskedValue &asked)
{
  const enum_field_types type= item->field_type();
  asked.sql= value + "::VARCHAR";
  if (type == MYSQL_TYPE_DATE || type == MYSQL_TYPE_NEWDATE)
    return !asked.is_other(duckdb::LogicalTypeId::DATE);
  if (item->cmp_type() == INT_RESULT && type != MYSQL_TYPE_YEAR &&
      type != MYSQL_TYPE_BIT)
  {
    if (asked.type && asked.type->id() == duckdb::LogicalTypeId::BOOLEAN)
      asked.sql= value + "::TINYINT::VARCHAR";
    else if (asked.type && !asked.type->IsIntegral())
      return false;
    return true;
  }
  return item->cmp_type() == DECIMAL_RESULT && item->decimals &&
         item->real_item()->type() == Item::FIELD_ITEM &&
         !asked.is_other(duckdb::LogicalTypeId::DECIMAL) &&
         (!asked.type ||
          duckdb::DecimalType::GetScale(*asked.type) == item->decimals);
}

static bool ask_for_label(const Field *field, const std::string &value,
                          AskedValue &asked)
{
  const TYPELIB *labels= labels_of(static_cast<const Field_enum *>(field));
  asked.sql= value;
  for (uint i= 0; i < labels->count; i++)
  {
    String label;
    uint errors;
    label.copy(labels->type_names[i], labels->type_lengths[i], field->charset(),
               &my_charset_utf8mb4_bin, &errors);
    asked.misfits+=
        (i ? ", encode(" : "encode(" + value + ") NOT IN (encode(") +
        duckdb_string_literal(label.ptr(), label.length()) + ")";
  }
  asked.misfits+= ")";
  return labels->count > 0;
}

static bool ask_for_text(const Field *field, Item *item,
                         const std::string &value, AskedValue &asked)
{
  const bool is_text= item->result_type() == STRING_RESULT &&
                      item->cmp_type() == STRING_RESULT;
  if (is_text && (item->collation.collation == &my_charset_bin ||
                  asked.is_other(duckdb::LogicalTypeId::VARCHAR)))
    return false;
  if (field->real_type() == MYSQL_TYPE_ENUM ||
      field->real_type() == MYSQL_TYPE_SET)
    return is_text && ask_for_label(field, value, asked);
  asked.sql= value;
  if (!is_text && !ask_for_printed(item, value, asked))
    return false;

  asked.misfits=
      field->flags & BLOB_FLAG
          ? "strlen(" + asked.sql + ") > " +
                std::to_string(
                    static_cast<const Field_blob *>(field)->max_data_length())
          : "char_length(" + asked.sql + ") > " +
                std::to_string(field->char_length());
  if (!(field->flags & BLOB_FLAG) && field->charset()->mbmaxlen == 4 &&
      field->real_type() != MYSQL_TYPE_STRING)
    asked.limit= field->char_length();
  if (field->charset()->mbmaxlen < 4)
    asked.misfits+=
        " OR regexp_matches(" + asked.sql + ", '[^\\x{0}-\\x{" +
        (field->charset()->mbmaxlen == 1 ? "7F" : "FFFF") + "}]')";
  if (field->real_type() == MYSQL_TYPE_STRING)
    asked.sql= "rtrim(" + asked.sql + ", ' ')";
  return true;
}

static bool ask_for_time(const Field *field, Item *item,
                         const std::string &value, AskedValue &asked)
{
  const enum_field_types from= item->field_type(), to= field->type();
  const bool from_date= from == MYSQL_TYPE_DATE || from == MYSQL_TYPE_NEWDATE,
             from_instant= from == MYSQL_TYPE_TIMESTAMP;
  if (item->cmp_type() != TIME_RESULT ||
      (!from_date && !from_instant && from != MYSQL_TYPE_DATETIME) ||
      asked.is_other(from_date      ? duckdb::LogicalTypeId::DATE
                     : from_instant ? duckdb::LogicalTypeId::TIMESTAMP_TZ
                                    : duckdb::LogicalTypeId::TIMESTAMP))
    return false;
  asked.sql= value;
  if (to == MYSQL_TYPE_DATE)
  {
    if (from_date)
      return true;
    asked.sql= value + "::DATE";
    asked.misfits= asked.sql + "::TIMESTAMP <> " + value;
    return !from_instant;
  }
  if (!from_date)
  {
    if (item->decimals > field->decimals())
      return false;
    if (field->decimals() < TIME_SECOND_PART_DIGITS && to == MYSQL_TYPE_DATETIME &&
        !from_instant)
      asked.limit= (longlong) log_10_int[TIME_SECOND_PART_DIGITS -
                                         field->decimals()];
    if (field->decimals() < TIME_SECOND_PART_DIGITS)
      asked.misfits=
          "epoch_us(" + value + ") % " +
          std::to_string((longlong) log_10_int[TIME_SECOND_PART_DIGITS -
                                               field->decimals()]) +
          " <> 0";
  }
  const std::string local= from_date || from_instant ? value + "::TIMESTAMP"
                                                     : value;
  if (to == MYSQL_TYPE_DATETIME)
  {
    asked.sql= local;
    return true;
  }
  if (to != MYSQL_TYPE_TIMESTAMP || from_instant)
    return to == MYSQL_TYPE_TIMESTAMP;
  /* A time that the clocks skip gives a warning, one before 1970 an error */
  asked.sql= "mariadb_to_timestamptz(" + local + ")";
  asked.misfits+= (asked.misfits.empty() ? "" : " OR ") + local +
                  " NOT BETWEEN TIMESTAMP '1970-01-02' AND "
                  "TIMESTAMP '2038-01-18' OR " +
                  asked.sql + "::TIMESTAMP <> " + local;
  return true;
}

/** column = a value that a query calculates. All that would change it misfits. */
static bool ask_for_value(const Field *field, Item *item, size_t number,
                          AskedValue &asked)
{
  if (item->cols() != 1 || !item->fixed() ||
      item->type() == Item::DEFAULT_VALUE_ITEM ||
      item->type() == Item::CONTEXTUALLY_TYPED_VALUE_ITEM)
    return false;
  const std::string value= "\"" + dml_value_name(number) + "\"";
  if (!(is_text(field)
            ? ask_for_text(field, item, value, asked)
        : is_integer(field) || is_short_decimal(field) || is_float(field)
            ? ask_for_number(field, item, value, asked)
            : ask_for_time(field, item, value, asked)))
    return false;
  if (!field->real_maybe_null())
    asked.misfits+=
        (asked.misfits.empty() ? "" : " OR ") + value + " IS NULL";
  if (!asked.misfits.empty())
    asked.misfits= "(" + asked.misfits + ")";
  return true;
}

static bool can_assign_directly(const Field *field)
{
  switch (field->type())
  {
  case MYSQL_TYPE_DATE:
  case MYSQL_TYPE_DATETIME:
  case MYSQL_TYPE_TIMESTAMP:
  case MYSQL_TYPE_TIME:
  case MYSQL_TYPE_YEAR:
    return true;
  default:
    return is_integer(field) || is_short_decimal(field) || is_float(field) ||
           is_text(field);
  }
}

static bool change_case(TABLE *table, Field *field, Item *value,
                        AskedValue &asked)
{
  if (field->real_type() != MYSQL_TYPE_VARCHAR ||
      !is_utf8(field->charset()) || field->charset()->mbmaxlen != 4 ||
      value->collation.collation != field->charset())
    return false;
  const bool upper= dynamic_cast<Item_func_ucase *>(value);
  if ((!upper && !dynamic_cast<Item_func_lcase *>(value)) ||
      own_field(table, static_cast<Item_func *>(value)->arguments()[0]) != field)
    return false;
  const char *name= upper ? MARIADB_UPPER : MARIADB_LOWER;
  return ask_for_text(field, value,
                      std::string(name) + "(" + column_name(field) + ", " +
                          std::to_string(field->charset()->number) + ")",
                      asked);
}

static std::string increment_of(TABLE *table, Field *field, Item *value)
{
  if (!is_integer(field) || field->is_unsigned() || field->real_maybe_null() ||
      value->type() != Item::FUNC_ITEM || value->result_type() != INT_RESULT)
    return {};
  auto *function= static_cast<Item_func *>(value);
  const char *op= function->func_name();
  Item **args= function->arguments();
  if (function->argument_count() != 2 || (strcmp(op, "+") && strcmp(op, "-")) ||
      own_field(table, args[0]) != field || !dynamic_cast<Item_int *>(args[1]) ||
      args[1]->unsigned_flag)
    return {};
  const longlong step= args[1]->val_int();
  if (!step || args[1]->null_value)
    return {};
  const std::string operation= *op == '+' ? "add" : "subtract";
  return "CAST(" + operation + "(" + column_name(field) + ", " +
         std::to_string(step) + ") AS " + column_type(field) + ")";
}

bool build_duckdb_assignments(THD *thd, TABLE *table, List<Item> &fields,
                              List<Item> &values, bool can_ask,
                              const std::vector<duckdb::LogicalType> *types,
                              DuckdbAssignments &result)
{
  std::vector<my_bitmap_map> buffer(bitmap_buffer_size(table->s->fields) /
                                        sizeof(my_bitmap_map) +
                                    1);
  MY_BITMAP assigned;
  my_bitmap_init(&assigned, buffer.data(), table->s->fields);

  MY_BITMAP *old_maps[2];
  dbug_tmp_use_all_columns(table, old_maps, &table->read_set,
                           &table->write_set);
  bool by_row= false;
  size_t next_type= 0;
  std::vector<std::pair<std::string, std::string>> casts;
  std::string counted, stored;
  bool stores_all= true, increments= false, checks_range= true;
  auto add= [&](Field *field, const std::string &value) {
    const std::string column= column_name(field),
                      cast= "CAST(" + value + " AS " + column_type(field) + ")",
                      comma= result.set.empty() ? "" : ", ";
    result.set+= comma + column + " = " + cast;
    casts.emplace_back(column, cast);
    result.replaced+= comma + cast + " AS " + column;
  };

  List_iterator_fast<Item> field_it(fields), value_it(values);
  while (Item *item= field_it++)
  {
    Item *value= value_it++;
    Field *field= own_field(table, item);
    if (!value || !field || !can_assign_directly(field) ||
        is_padded(thd, field) ||
        in_primary_key(field) || field->vcol_info ||
        (field->flags & AUTO_INCREMENT_FLAG) ||
        bitmap_is_set(&assigned, field->field_index))
    {
      by_row= true;
      break;
    }
    /* MariaDB takes the new value of a column that was assigned before */
    const bool can_ask_for_it= can_ask && !depends_on(table, value, &assigned);
    bitmap_set_bit(&assigned, field->field_index);
    std::string sql, misfits, unscaled;
    bool only_range= false;
    AskedValue asked;
    bool is_asked= false;
    if (types && next_type < types->size())
      asked.type= &(*types)[next_type];
    const bool is_default= is_plain_default(field, value);
    if (is_default || is_constant(table, value))
    {
      if ((!is_default && (value->type() == Item::DEFAULT_VALUE_ITEM ||
                           value->type() ==
                               Item::CONTEXTUALLY_TYPED_VALUE_ITEM)) ||
          store_silently(thd, value, field))
      {
        by_row= true;
        break;
      }
      sql= value_literal(field);
      result.constant_text= is_text(field) && !field->real_maybe_null();
    }
    else if (fields.elements == 1 && change_case(table, field, value, asked))
    {
      result.reads_row= true;
      sql= asked.sql;
      misfits= asked.misfits;
    }
    else if (!build_number(thd, table, &assigned, field, value, sql, misfits,
                           only_range, unscaled))
    {
      if (!can_ask_for_it ||
          !ask_for_value(field, value, result.is_asked.size(), asked))
      {
        by_row= true;
        break;
      }
      is_asked= true;
      sql= asked.sql;
      misfits= asked.misfits;
      next_type++;
    }
    else
      result.reads_row= true;
    result.is_asked.push_back(is_asked);
    if (misfits.empty() || only_range || asked.limit)
      stored= column_name(field) + " = " MARIADB_STORE "(" +
              column_name(field) + ", " +
              (only_range || (asked.limit && !is_text(field))
                   ? sql
                   : "CAST(" + sql + " AS " + column_type(field) + ")") +
              (asked.limit ? ", " + std::to_string(field->real_maybe_null()
                                                       ? asked.limit
                                                       : -asked.limit)
                           : "") +
              ")";
    else
      stored.clear();
    stores_all= stores_all && !stored.empty();
    result.one_row_set+= (result.one_row_set.empty() ? "" : ", ") + stored;
    add(field, sql);
    checks_range&= only_range && !field->is_unsigned();
    if (!unscaled.empty())
      casts.back().second= "CAST(" + unscaled + " AS " + column_type(field) + ")";
    if (only_range)
      if (const auto increment= increment_of(table, field, value);
          !increment.empty())
      {
        casts.back().second= increment;
        increments= true;
      }
    result.changed+= (result.changed.empty() ? "(" : " OR ") +
                     differs(field, sql, "TRY_CAST");
    counted+= (counted.empty() ? "(" : " OR ") + differs(field, sql, "CAST");
    if (!misfits.empty())
      result.misfits+= (result.misfits.empty() ? "" : " OR ") + misfits;
  }
  result.changed+= ")";
  counted+= ")";
  result.changes_every_row= increments && checks_range;
  const size_t assignments= casts.size();

  for (Field **field= table->field; !by_row && *field; field++)
  {
    if (!(*field)->has_update_default_function() ||
        bitmap_is_set(&assigned, (*field)->field_index))
      continue;
    (*field)->set_time();
    bitmap_set_bit(&assigned, (*field)->field_index);
    add(*field, value_literal(*field));
  }
  for (size_t i= 0; i < casts.size(); i++)
    result.counting_set+=
        (i ? ", " : "") + casts[i].first + " = " +
        (result.changes_every_row ? casts[i].second
         : i >= assignments ? "CASE WHEN " + counted + " THEN " +
                                casts[i].second + " ELSE " + casts[i].first +
                                " END"
         : i ? casts[i].second
             : MARIADB_CHANGE "(" + casts[i].second + ", " + counted +
                   ", " + (result.misfits.empty() ? "false" : result.misfits) +
                   ")");
  result.constant_text&= casts.size() == 1;
  if (casts.size() == 1 && !stored.empty())
  {
    result.storing_set= stored;
    if (!result.changes_every_row)
      result.counting_set= stored;
  }
  /* With a column ON UPDATE it has to be known whether the row changes */
  if (!stores_all || casts.size() != assignments)
    result.one_row_set.clear();
  by_row= by_row || has_generated_column_on(table, &assigned) ||
          find_violations(thd, table, &assigned, result.violations);
  dbug_tmp_restore_column_maps(&table->read_set, &table->write_set, old_maps);
  return by_row;
}

} // namespace myduck
