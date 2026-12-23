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
#include "sql_time.h"
#include "tztime.h"
#include "my_decimal.h"
#include "mariadb_compat.h"

#undef UNKNOWN

#include "duckdb_direct_dml.h"

#include "duckdb.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/vector_operations/ternary_executor.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"

#include "dml_convertor.h"
#include "duckdb_foreign_key.h"
#include "duckdb_mariadb_round.h"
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
  for (auto *set : {&compare, &like})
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

static bool is_text(const Field *field)
{
  if (!field->has_charset())
    return false;
  static const LEX_CSTRING names[]= {
      {STRING_WITH_LEN("char")},       {STRING_WITH_LEN("varchar")},
      {STRING_WITH_LEN("tinytext")},   {STRING_WITH_LEN("text")},
      {STRING_WITH_LEN("mediumtext")}, {STRING_WITH_LEN("longtext")},
      {STRING_WITH_LEN("enum")},       {STRING_WITH_LEN("set")}};
  const Name type= field->type_handler()->name();
  return std::any_of(std::begin(names), std::end(names),
                     [&](const LEX_CSTRING &name) {
                       return type.eq(name);
                     });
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
static bool is_unstable(const TABLE *table, Item *item)
{
  if (item->type() == Item::CACHE_ITEM)
  {
    Item *original= static_cast<Item_cache *>(item)->get_example();
    return original && is_unstable(table, original);
  }
  if (item->type() == Item::COND_ITEM)
  {
    List_iterator_fast<Item> it(*static_cast<Item_cond *>(item)->argument_list());
    while (Item *part= it++)
      if (is_unstable(table, part))
        return true;
    return false;
  }
  if (item->type() != Item::FUNC_ITEM)
    return false;
  auto *function= static_cast<Item_func *>(item);
  const LEX_CSTRING name= function->func_name_cstring();
  if (function->functype() == Item_func::SUSERVAR_FUNC ||
      std::string(name.str, name.length) == "last_insert_id")
    return true;
  if (function->functype() == Item_func::GUSERVAR_FUNC)
    return table->triggers || table->in_use->lex->uses_stored_routines();
  for (uint i= 0; i < function->argument_count(); i++)
    if (is_unstable(table, function->arguments()[i]))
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
  List_iterator_fast<Item> it(*list->argument_list());
  while (Item *item= it++)
  {
    const DuckdbCondition part= build(item);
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

static bool depends_on(TABLE *table, Virtual_column_info *check,
                       const MY_BITMAP *fields)
{
  MY_BITMAP *read_set= table->read_set, used;
  std::vector<my_bitmap_map> buffer(bitmap_buffer_size(table->s->fields) /
                                        sizeof(my_bitmap_map) +
                                    1);
  my_bitmap_init(&used, buffer.data(), table->s->fields);
  table->read_set= &used;
  walk_with_subqueries(check->expr, &Item::register_field_in_read_map, table);
  table->read_set= read_set;
  return bitmap_is_overlapping(&used, fields);
}

static bool has_check_on(TABLE *table, const MY_BITMAP *fields)
{
  if (table->check_constraints)
    for (Virtual_column_info **check= table->check_constraints; *check;
         check++)
      if (depends_on(table, *check, fields))
        return true;
  return false;
}

/** Convert as UPDATE does. @return true if that is not possible silently */
static bool store_silently(THD *thd, Item *value, Field *field)
{
  ConversionWatch watch(thd);
  return value->save_in_field(field, false) || watch.raised;
}

static std::string value_literal(Field *field)
{
  String literal;
  append_field_value_to_sql(literal, field);
  return std::string(literal.ptr(), literal.length());
}

/** Whether a number with the scale of the column is out of its range */
static std::string misfits_in(const Field *field, const std::string &number)
{
  if (is_integer(field))
  {
    const uint bits= field->pack_length() * 8;
    const duckdb::hugeint_t one(1);
    const duckdb::hugeint_t top= one << duckdb::hugeint_t(
                                     field->is_unsigned() ? bits : bits - 1);
    const std::string low=
        field->is_unsigned() ? "0" : "-" + top.ToString();
    return number + " NOT BETWEEN (" + low + ")::HUGEINT AND " +
           (top - one).ToString() + "::HUGEINT";
  }
  const auto *decimal= static_cast<const Field_new_decimal *>(field);
  const std::string misfits=
      "abs(" + number + ") >= ('1' || repeat('0', " +
      std::to_string(decimal->precision - field->decimals()) +
      "))::DECIMAL(38," + std::to_string(field->decimals()) + ")";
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

  /** The number as a DECIMAL with more digits after the point, or fewer */
  std::string as_decimal(uint digits) const
  {
    return sql + "::DECIMAL(38," + std::to_string(digits) + ")";
  }
  /** The smallest type that holds it */
  std::string as_decimal() const
  {
    if (is_bigint && !digits)
      return sql;
    return sql + "::DECIMAL(" +
           std::to_string(std::max(integer_digits + scale, 1U)) + "," +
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
  if (++number.integer_digits + number.scale > 38)
    return false;
  number.scale= (uint) digits;
  number.sql= "(" + number.as_decimal(number.scale) + ")";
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
              "," + std::to_string(increment) + ")::DECIMAL(38," +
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
    number.sql= "(" + a.sql + "::HUGEINT % " + b.sql + "::HUGEINT)";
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
    number.integer_digits++;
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
    number.sql= "(" + a.as_decimal(a.scale) + " * " + b.as_decimal() + ")";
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
            : "(" + a.as_decimal(number.scale) + " " + name + " " +
                  b.as_decimal(number.scale) + ")";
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
                         std::string &misfits, bool &only_range)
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
  const auto *decimal= static_cast<const Field_new_decimal *>(field);
  if (!is_integer(field) && number.integer_digits + (kept < number.scale) <=
                                decimal->precision - kept)
    misfits= "false";
  else if (!is_integer(field) && decimal->precision > 37)
    return false;
  else
    misfits= misfits_in(field, value);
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

static std::string differs(const Field *field, const std::string &value)
{
  const std::string column= column_name(field);
  return is_text(field)
             ? "encode(" + column + ") IS DISTINCT FROM encode(" + value + ")"
             : column + " IS DISTINCT FROM " + value;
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

bool build_duckdb_assignments(THD *thd, TABLE *table, List<Item> &fields,
                              List<Item> &values, DuckdbAssignments &result)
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
  auto add= [&](Field *field, const std::string &value) {
    const std::string column= column_name(field);
    result.set+= (result.set.empty() ? "" : ", ") + column + " = CAST(" +
                 value + " AS " +
                 (is_text(field) ? "VARCHAR"
                                 : FieldConvertor::convert_type(field)) +
                 ")";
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
        bitmap_test_and_set(&assigned, field->field_index))
    {
      by_row= true;
      break;
    }
    std::string sql, misfits;
    bool only_range= false;
    if (is_constant(table, value))
    {
      if (value->type() == Item::DEFAULT_VALUE_ITEM ||
          value->type() == Item::CONTEXTUALLY_TYPED_VALUE_ITEM ||
          store_silently(thd, value, field))
      {
        by_row= true;
        break;
      }
      sql= value_literal(field);
    }
    else if (!build_number(thd, table, &assigned, field, value, sql, misfits,
                           only_range))
    {
      by_row= true;
      break;
    }
    add(field, sql);
    result.changed+= (result.changed.empty() ? "(" : " OR ") +
                     differs(field, sql);
    if (!misfits.empty())
      result.misfits+= (result.misfits.empty() ? "" : " OR ") + misfits;
  }
  result.changed+= ")";

  for (Field **field= table->field; !by_row && *field; field++)
  {
    if (!(*field)->has_update_default_function() ||
        bitmap_is_set(&assigned, (*field)->field_index))
      continue;
    (*field)->set_time();
    bitmap_set_bit(&assigned, (*field)->field_index);
    add(*field, value_literal(*field));
  }
  by_row= by_row || table->vfield || has_check_on(table, &assigned);
  dbug_tmp_restore_column_maps(&table->read_set, &table->write_set, old_maps);
  return by_row;
}

} // namespace myduck
