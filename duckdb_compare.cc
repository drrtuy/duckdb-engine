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

#define MYSQL_SERVER 1
#include <my_global.h>
#include <arpa/inet.h>
#include "sql_class.h"
#include "item_cmpfunc.h"
#include "item_subselect.h"

#undef UNKNOWN

#include "duckdb_compare.h"
#include "duckdb_query.h"
#include "duckdb_charset_collation.h"
#include "duckdb/common/types/value.hpp"

#include <algorithm>
#include <string>

template <class T>
auto labels_of(const T *field, int) -> decltype(field->typelib())
{
  return field->typelib();
}

template <class T> const TYPELIB *labels_of(const T *field, long)
{
  return field->typelib;
}

const TYPELIB *duckdb_enum_labels(const Field_enum *field)
{
  return labels_of(field, 0);
}

static thread_local Duckdb_datetime_texts *datetime_texts;

Duckdb_datetime_collection::Duckdb_datetime_collection(
    Duckdb_datetime_texts *texts)
{
  datetime_texts= texts;
}

Duckdb_datetime_collection::~Duckdb_datetime_collection()
{
  datetime_texts= nullptr;
}

static thread_local bool collations_cross_engines;

Duckdb_collation_check::Duckdb_collation_check(bool joins_engines)
{
  collations_cross_engines= joins_engines;
}

Duckdb_collation_check::~Duckdb_collation_check()
{
  collations_cross_engines= false;
}

namespace
{
enum class Kind
{
  ANY,
  INTEGER,
  DECIMAL,
  REAL,
  YEAR,
  BIT,
  TEXT,
  BINARY,
  LABELS,
  DATE,
  DATETIME,
  TIME,
  INET4,
  INET6,
  UUID
};

enum class Op
{
  EQUAL,
  LESS,
  LESS_EQUAL,
  GREATER,
  GREATER_EQUAL
};

struct Operand
{
  Kind kind= Kind::ANY;
  bool constant= false;
  Item *item= nullptr;
  Field *field= nullptr;
  std::string text;
};

bool is_number(Kind kind)
{
  return kind == Kind::INTEGER || kind == Kind::DECIMAL || kind == Kind::REAL ||
         kind == Kind::YEAR;
}

Kind kind_of(Item *item, Field *field)
{
  if (field)
  {
    if (field->real_type() == MYSQL_TYPE_ENUM ||
        field->real_type() == MYSQL_TYPE_SET)
      return Kind::LABELS;
    if (field->real_type() == MYSQL_TYPE_YEAR)
      return Kind::YEAR;
    if (field->real_type() == MYSQL_TYPE_BIT)
      return Kind::BIT;
  }
  const LEX_CSTRING type= item->type_handler()->name().lex_cstring();
  if (!strcmp(type.str, "inet4"))
    return Kind::INET4;
  if (!strcmp(type.str, "inet6"))
    return Kind::INET6;
  if (!strcmp(type.str, "uuid"))
    return Kind::UUID;
  switch (item->cmp_type())
  {
  case INT_RESULT:
    return Kind::INTEGER;
  case DECIMAL_RESULT:
    return Kind::DECIMAL;
  case REAL_RESULT:
    return Kind::REAL;
  case STRING_RESULT:
    return item->collation.collation == &my_charset_bin ? Kind::BINARY
                                                        : Kind::TEXT;
  case TIME_RESULT:
    switch (item->field_type())
    {
    case MYSQL_TYPE_DATE:
    case MYSQL_TYPE_NEWDATE:
      return Kind::DATE;
    case MYSQL_TYPE_TIME:
    case MYSQL_TYPE_TIME2:
      return Kind::TIME;
    default:
      return Kind::DATETIME;
    }
  default:
    return Kind::ANY;
  }
}

bool has_only(const std::string &text, const char *characters)
{
  return !text.empty() &&
         text.find_first_not_of(characters) == std::string::npos;
}

Operand operand(Item *item)
{
  Operand result;
  result.item= item->real_item();
  if (result.item->type() == Item::NULL_ITEM ||
      (result.item->type() == Item::FUNC_ITEM &&
       static_cast<Item_func *>(result.item)->functype() ==
           Item_func::GUSERVAR_FUNC))
    return result;
  if (result.item->type() == Item::FIELD_ITEM)
  {
    result.field= static_cast<Item_field *>(result.item)->field;
    result.kind= kind_of(result.item, result.field);
    return result;
  }
  result.constant= result.item->type() != Item::SUBSELECT_ITEM &&
                   result.item->const_item() &&
                   !result.item->with_subquery() &&
                   !result.item->is_expensive();
  if (result.item->type() == Item::PARAM_ITEM &&
      static_cast<Item_param *>(result.item)->has_no_value())
    return result;
  result.kind= kind_of(result.item, nullptr);
  if (result.constant && (is_number(result.kind) || result.kind == Kind::TEXT ||
                          result.kind == Kind::BINARY))
  {
    StringBuffer<64> buffer;
    const String *value= result.item->val_str(&buffer);
    if (!value)
    {
      result.kind= Kind::ANY;
      return result;
    }
    result.text.assign(value->ptr(), value->length());
  }
  if (result.constant && is_number(result.kind) &&
      !has_only(result.text, "0123456789.eE+-"))
    result.kind= Kind::BINARY;
  return result;
}

bool exact_number(const std::string &text, const Operand &column)
{
  const size_t digits_from= text[0] == '-' ? 1 : 0;
  if (column.kind == Kind::REAL)
  {
    char *end;
    strtod(text.c_str(), &end);
    return has_only(text, "0123456789.eE+-") && !*end;
  }
  const size_t point= text.find('.');
  const std::string whole= text.substr(
      digits_from, point == std::string::npos ? point : point - digits_from);
  const std::string fraction=
      point == std::string::npos ? "" : text.substr(point + 1);
  if (!has_only(whole, "0123456789") ||
      (point != std::string::npos && !has_only(fraction, "0123456789")))
    return false;
  if (column.kind == Kind::DECIMAL)
  {
    const uint scale= column.item->decimals;
    const uint intg= column.item->decimal_precision() - scale;
    return fraction.size() <= scale && whole.size() <= std::max(intg, 1U);
  }
  if (point != std::string::npos || whole.size() > 18)
    return false;
  const longlong number= strtoll(text.c_str(), nullptr, 10);
  if (column.kind == Kind::YEAR)
    return number >= 1901 && number <= 2155;
  longlong bits= 32;
  switch (column.field ? column.field->real_type() : MYSQL_TYPE_LONG)
  {
  case MYSQL_TYPE_TINY:
    bits= 8;
    break;
  case MYSQL_TYPE_SHORT:
    bits= 16;
    break;
  case MYSQL_TYPE_INT24:
    bits= 24;
    break;
  case MYSQL_TYPE_LONGLONG:
    return true;
  default:
    break;
  }
  const longlong limit= 1LL << (bits - 1);
  if (column.field && (column.field->flags & UNSIGNED_FLAG))
    return number >= 0 && number < limit * 2;
  return number >= -limit && number < limit;
}

bool converts(const std::string &text, const duckdb::LogicalType &type)
{
  return static_cast<bool>(duckdb::Value(text).DefaultTryCastAs(type));
}

bool date_differs(const std::string &text, Kind column, Op op)
{
  if (column == Kind::DATETIME && text.find('+') != std::string::npos)
    return false;
  if (text.size() < 8 || !has_only(text, "0123456789-:. T") || text[4] != '-' ||
      !converts(text, duckdb::LogicalType::TIMESTAMP))
    return true;
  const size_t clock= text.find_first_of(" T");
  return column == Kind::DATE && op != Op::LESS_EQUAL && op != Op::GREATER &&
         clock != std::string::npos &&
         text.find_first_of("123456789", clock) != std::string::npos;
}

bool canonical_address(const std::string &text, int family)
{
  unsigned char address[sizeof(in6_addr)];
  char printed[INET6_ADDRSTRLEN];
  return inet_pton(family, text.c_str(), address) == 1 &&
         inet_ntop(family, address, printed, sizeof(printed)) &&
         text == printed;
}

bool same_width(const Operand &column, const Operand &other)
{
  const uint bits= column.field ? column.field->field_length : 0;
  if (other.kind == Kind::BIT)
    return other.field && other.field->field_length == bits;
  return other.constant &&
         !strcmp(other.item->type_handler()->name().ptr(), "hex_hybrid") &&
         other.text.size() == (bits + 7) / 8;
}

bool labels_compare_as_bytes(const Field *field, const std::string &text)
{
  if (!field || field->real_type() != MYSQL_TYPE_ENUM)
    return false;
  const TYPELIB *labels=
      duckdb_enum_labels(static_cast<const Field_enum *>(field));
  CHARSET_INFO *charset= field->charset();
  for (uint i= 0; i < labels->count; i++)
  {
    const std::string label(labels->type_names[i], labels->type_lengths[i]);
    const int collated= charset->strnncollsp(label.data(), label.size(),
                                             text.data(), text.size());
    const int bytes= label.compare(text);
    if ((collated > 0) - (collated < 0) != (bytes > 0) - (bytes < 0))
      return false;
  }
  return true;
}

bool bound_later()
{
  const THD *thd= current_thd;
  return thd->lex->param_list.elements || thd->spcont;
}

bool orders_as_bytes(const std::string &text)
{
  return std::all_of(text.begin(), text.end(), [](unsigned char c) {
    return (c >= ' ' && c <= '9') || (c >= 'A' && c <= 'Z') ||
           (c >= 'a' && c <= 'z');
  });
}

bool compares_differently(Operand a, Operand b, Op op)
{
  if (a.kind == Kind::ANY || b.kind == Kind::ANY)
    return false;
  if (a.constant && !b.constant)
  {
    std::swap(a, b);
    if (op == Op::LESS)
      op= Op::GREATER;
    else if (op == Op::GREATER)
      op= Op::LESS;
    else if (op == Op::LESS_EQUAL)
      op= Op::GREATER_EQUAL;
    else if (op == Op::GREATER_EQUAL)
      op= Op::LESS_EQUAL;
  }
  const bool orders= op != Op::EQUAL;
  const bool text_constant= b.kind == Kind::TEXT && b.constant;
  if (is_number(a.kind))
  {
    if (is_number(b.kind))
      return a.kind == Kind::YEAR && b.constant && b.text != "0" &&
             !exact_number(b.text, a);
    if (b.kind != Kind::TEXT)
      return true;
    if (b.constant)
      return !exact_number(b.text, a);
    return a.kind == Kind::YEAR;
  }
  switch (a.kind)
  {
  case Kind::BIT:
    return !same_width(a, b);
  case Kind::TEXT:
    if (b.kind == Kind::TEXT)
      return orders && b.constant && bound_later() &&
             !orders_as_bytes(b.text);
    if (is_number(b.kind))
      return b.kind == Kind::YEAR ||
             myduck::statement_casts_explicitly();
    if (b.kind == Kind::LABELS)
      return false;
    if (b.kind == Kind::BINARY || b.kind == Kind::DATE ||
        b.kind == Kind::DATETIME || b.kind == Kind::TIME)
      return b.constant;
    return true;
  case Kind::BINARY:
    return b.kind != Kind::BINARY && b.kind != Kind::TEXT &&
           b.kind != Kind::LABELS;
  case Kind::LABELS:
    if (b.kind == Kind::LABELS)
      return orders;
    if (orders && text_constant)
      return !labels_compare_as_bytes(a.field, b.text);
    return b.kind != Kind::TEXT && (b.kind != Kind::BINARY || b.constant);
  case Kind::DATE:
  case Kind::DATETIME:
    if (b.kind == Kind::DATE || b.kind == Kind::DATETIME)
      return false;
    if (b.kind != Kind::TEXT)
      return true;
    return b.constant && date_differs(b.text, a.kind, op);
  case Kind::TIME:
    if (b.kind == Kind::TIME)
      return false;
    if (b.kind != Kind::TEXT)
      return true;
    return b.constant &&
           (!has_only(b.text, "0123456789:.") ||
            b.text.find(':') == std::string::npos ||
            !converts(b.text, duckdb::LogicalType::TIME));
  case Kind::INET4:
  case Kind::INET6:
    if (orders)
      return true;
    if (b.kind == a.kind)
      return false;
    return !text_constant ||
           !canonical_address(b.text,
                              a.kind == Kind::INET4 ? AF_INET : AF_INET6);
  case Kind::UUID:
    if (orders)
      return true;
    if (b.kind == Kind::UUID)
      return false;
    return !text_constant || (b.text.size() != 36 && b.text.size() != 32) ||
           !converts(b.text, duckdb::LogicalType::UUID);
  default:
    return false;
  }
}

bool written_text(Item *item, std::string &text)
{
  item= item->real_item();
  if (item->type() == Item::CACHE_ITEM)
  {
    Item *cached= static_cast<Item_cache *>(item)->get_item();
    if (!cached)
      return false;
    item= cached->real_item();
  }
  if ((item->type() != Item::CONST_ITEM && item->type() != Item::PARAM_ITEM) ||
      item->cmp_type() != STRING_RESULT)
    return false;
  StringBuffer<64> buffer;
  const String *value= item->val_str(&buffer);
  if (!value)
    return false;
  text.assign(value->ptr(), value->length());
  return true;
}

bool compares_date_with_datetime(Item *date, Item *constant)
{
  date= date->real_item();
  std::string text;
  if (date->type() != Item::FIELD_ITEM ||
      kind_of(date, static_cast<Item_field *>(date)->field) != Kind::DATE ||
      !written_text(constant, text) || text.size() < 16 || text.size() > 26 ||
      !has_only(text, "0123456789-:. T") || text[4] != '-' ||
      text[7] != '-' || (text[10] != ' ' && text[10] != 'T') ||
      text[13] != ':' || text.find_first_of("123456789", 11) == std::string::npos ||
      !converts(text, duckdb::LogicalType::TIMESTAMP))
    return false;
  datetime_texts->against_dates.insert(text);
  return true;
}

bool items_differ(Item *left, Item *right, Op op, bool rewritable= false,
                  bool either_side= false)
{
  if (left->cols() > 1 || right->cols() > 1)
  {
    Item *a= left->real_item(), *b= right->real_item();
    if (a->type() != Item::ROW_ITEM || b->type() != Item::ROW_ITEM ||
        a->cols() != b->cols())
      return false;
    for (uint i= 0; i < a->cols(); i++)
      if (items_differ(a->element_index(i), b->element_index(i), op))
        return true;
    return false;
  }
  if (datetime_texts)
  {
    if (rewritable && (compares_date_with_datetime(left, right) ||
                       (either_side && compares_date_with_datetime(right, left))))
      return false;
    std::string text;
    for (Item *side : {left, right})
      if (written_text(side, text))
        datetime_texts->elsewhere.insert(text);
  }
  return compares_differently(operand(left), operand(right), op);
}

bool is_column_text(Item *item)
{
  return item->cmp_type() == STRING_RESULT &&
         item->collation.derivation <= DERIVATION_IMPLICIT &&
         item->collation.collation != &my_charset_bin;
}

bool collations_clash(Item *left, Item *right)
{
  if (!collations_cross_engines || !is_column_text(left) ||
      !is_column_text(right))
    return false;
  std::string warning;
  return myduck::get_duckdb_collation(left->collation.collation, warning) !=
         myduck::get_duckdb_collation(right->collation.collation, warning);
}

bool meets_collations(Item_func *function)
{
  switch (function->functype())
  {
  case Item_func::EQ_FUNC:
  case Item_func::EQUAL_FUNC:
  case Item_func::NE_FUNC:
  case Item_func::LT_FUNC:
  case Item_func::LE_FUNC:
  case Item_func::GT_FUNC:
  case Item_func::GE_FUNC:
  case Item_func::LIKE_FUNC:
  case Item_func::BETWEEN:
  case Item_func::IN_FUNC:
  case Item_func::CASE_SIMPLE_FUNC:
  case Item_func::CASE_SEARCHED_FUNC:
    break;
  default:
  {
    const LEX_CSTRING name= function->func_name_cstring();
    bool chooses= false;
    for (const char *other : {"coalesce", "if", "ifnull", "nullif", "greatest",
                              "least", "strcmp", "field"})
      chooses|= !strcmp(name.str, other);
    if (!chooses)
      return false;
  }
  }
  Item **args= function->arguments();
  for (uint i= 0; i < function->argument_count(); i++)
    for (uint j= i + 1; j < function->argument_count(); j++)
      if (collations_clash(args[i], args[j]))
        return true;
  return false;
}

bool columns_clash(st_select_lex *one, st_select_lex *other)
{
  List_iterator_fast<Item> first(one->item_list);
  List_iterator_fast<Item> second(other->item_list);
  Item *left, *right;
  while ((left= first++) && (right= second++))
    if (collations_clash(left, right))
      return true;
  return false;
}

bool unites_collations(st_select_lex *select)
{
  for (st_select_lex *next= select->next_select(); next;
       next= next->next_select())
    if (columns_clash(select, next))
      return true;
  return false;
}

bool mixes_texts_and_numbers(Item **items, uint count)
{
  if (operand(items[0]).kind != Kind::TEXT)
    return false;
  bool texts= false, numbers= false;
  for (uint i= 1; i < count; i++)
  {
    const Kind kind= operand(items[i]).kind;
    texts|= kind == Kind::TEXT;
    numbers|= is_number(kind);
  }
  return texts && numbers;
}

bool labels_sort_as_strings(const Field *field)
{
  const TYPELIB *labels=
      duckdb_enum_labels(static_cast<const Field_enum *>(field));
  if (field->real_type() == MYSQL_TYPE_SET)
  {
    for (uint i= 0; i < labels->count; i++)
      if (!has_only(std::string(labels->type_names[i], labels->type_lengths[i]),
                    "abcdefghijklmnopqrstuvwxyz0123456789"))
        return false;
    return true;
  }
  for (uint i= 0; i < labels->count; i++)
    if (!labels_compare_as_bytes(
            field, std::string(labels->type_names[i], labels->type_lengths[i])))
      return false;
  return true;
}

bool labels_in_order(const Field *field)
{
  if (field->real_type() != MYSQL_TYPE_ENUM)
    return false;
  const TYPELIB *labels=
      duckdb_enum_labels(static_cast<const Field_enum *>(field));
  CHARSET_INFO *collation= field->charset();
  for (uint i= 1; i < labels->count; i++)
  {
    const uchar *a= (const uchar *) labels->type_names[i - 1];
    const uchar *b= (const uchar *) labels->type_names[i];
    const uint a_length= labels->type_lengths[i - 1];
    const uint b_length= labels->type_lengths[i];
    if (my_strnncoll(&my_charset_bin, a, a_length, b, b_length) >= 0 ||
        my_strnncoll(collation, a, a_length, b, b_length) >= 0)
      return false;
  }
  return true;
}
}

bool duckdb_extremes_differ(Item *item)
{
  const Operand value= operand(item);
  if (!value.constant && value.kind == Kind::LABELS)
    return !labels_sort_as_strings(value.field);
  return duckdb_sorts_differently(item);
}

bool duckdb_sorts_differently(Item *item)
{
  const Operand value= operand(item);
  if (value.constant)
    return false;
  if (value.kind == Kind::LABELS)
    return !labels_in_order(value.field);
  return value.kind == Kind::INET4 || value.kind == Kind::INET6 ||
         value.kind == Kind::UUID;
}

bool duckdb_condition_differs(Item *condition)
{
  if (!condition || condition->real_item()->type() == Item::COND_ITEM)
    return false;
  const Kind kind= operand(condition).kind;
  return kind != Kind::ANY && !is_number(kind);
}

bool duckdb_compares_differently(Item_func *function)
{
  Item **args= function->arguments();
  const uint count= function->argument_count();
  if (meets_collations(function))
    return true;
  switch (function->functype())
  {
  case Item_func::EQ_FUNC:
  case Item_func::EQUAL_FUNC:
  case Item_func::NE_FUNC:
    return items_differ(args[0], args[1], Op::EQUAL, true, true);
  case Item_func::LT_FUNC:
    return items_differ(args[0], args[1], Op::LESS, true, true);
  case Item_func::LE_FUNC:
    return items_differ(args[0], args[1], Op::LESS_EQUAL, true, true);
  case Item_func::GT_FUNC:
    return items_differ(args[0], args[1], Op::GREATER, true, true);
  case Item_func::GE_FUNC:
    return items_differ(args[0], args[1], Op::GREATER_EQUAL, true, true);
  case Item_func::BETWEEN:
    return mixes_texts_and_numbers(args, count) ||
           items_differ(args[0], args[1], Op::GREATER_EQUAL, true) ||
           items_differ(args[0], args[2], Op::LESS_EQUAL, true);
  case Item_func::IN_FUNC:
    if (mixes_texts_and_numbers(args, count))
      return true;
    for (uint i= 1; i < count; i++)
      if (items_differ(args[0], args[i], Op::EQUAL, true))
        return true;
    return false;
  case Item_func::CASE_SIMPLE_FUNC:
    for (uint i= 1; i <= (count - 1) / 2; i++)
      if (items_differ(args[0], args[i], Op::EQUAL))
        return true;
    return false;
  case Item_func::CASE_SEARCHED_FUNC:
    for (uint i= 0; i < count / 2; i++)
      if (duckdb_condition_differs(args[i]))
        return true;
    return false;
  case Item_func::NOT_FUNC:
  case Item_func::XOR_FUNC:
    for (uint i= 0; i < count; i++)
      if (duckdb_condition_differs(args[i]))
        return true;
    return false;
  default:
    break;
  }
  const LEX_CSTRING name= function->func_name_cstring();
  if (!strcmp(name.str, "nullif"))
    return items_differ(args[0], args[1], Op::EQUAL);
  for (const char *tests_truth :
       {"if", "istrue", "isnottrue", "isfalse", "isnotfalse"})
    if (!strcmp(name.str, tests_truth))
      return duckdb_condition_differs(args[0]);
  return false;
}

bool duckdb_subquery_compares_differently(st_select_lex *select)
{
  if (unites_collations(select))
    return true;
  Item_subselect *subquery= select->master_unit()->item;
  if (!subquery)
    return false;
  const auto type= subquery->substype();
  if (type != Item_subselect::IN_SUBS && type != Item_subselect::ALL_SUBS &&
      type != Item_subselect::ANY_SUBS)
    return false;
  Item *left= static_cast<Item_in_subselect *>(subquery)->left_exp();
  const Op op= type == Item_subselect::IN_SUBS ? Op::EQUAL : Op::LESS;
  List_iterator_fast<Item> values(select->item_list);
  for (uint i= 0; Item *value= values++; i++)
  {
    if (i >= left->cols())
      break;
    Item *tested= left->cols() == 1 ? left : left->element_index(i);
    if (collations_clash(tested, value) || items_differ(tested, value, op))
      return true;
  }
  return false;
}
