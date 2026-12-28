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
#include <type_traits>
#include "sql_class.h"
#include "sql_select.h"
#include "sql_window.h"
#include "sql_cte.h"
#include "log.h"

#undef UNKNOWN

#include "ha_duckdb.h"
#include "ha_duckdb_pushdown.h"
#include "duckdb_compare.h"
#include "duckdb_select.h"
#include "duckdb_query.h"
#include "duckdb_context.h"
#include "cross_engine_scan.h"
#include "duckdb_config.h"
#include "duckdb_timezone.h"
#include "duckdb_log.h"
#include "duckdb_mariadb_json.h"
#include "mariadb_dialect.h"
#include "mariadb_shape.h"
#include "item_func.h"
#include "sql_locale.h"
#include <algorithm>
#include "item_cmpfunc.h"
#include "item_sum.h"
#include "item_timefunc.h"
#include "item_windowfunc.h"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parser/sql_statement.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/query_node/recursive_cte_node.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/query_node/set_operation_node.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/tableref/joinref.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"

#include <cmath>
#include <mutex>
#include <set>
#include <string>
#include <unordered_set>

extern handlerton *duckdb_hton;

class Invisible_field_enumerator : public Field_enumerator
{
public:
  explicit Invisible_field_enumerator(THD *thd) : m_thd(thd) {}

  void visit_field(Item_field *item) override
  {
    if (m_found || !item->field || item->field->invisible == VISIBLE ||
        is_implicit_versioning_field(item))
      return;
    m_found= true;
  }

  bool found() const { return m_found; }

private:
  bool is_implicit_versioning_field(Item_field *item) const
  {
    for (TABLE_LIST *tbl= m_thd->lex->query_tables; tbl;
         tbl= tbl->next_global)
    {
      if (item == tbl->vers_conditions.field_start ||
          item == tbl->vers_conditions.field_end)
        return true;
    }
    return false;
  }

  THD *m_thd;
  bool m_found= false;
};

// MariaDB changed walk(processor, walk_subquery, arg) to
// walk(processor, arg, flags). Detect the signature for the installed SDK.
template <typename ItemType>
static void walk_field_refs(ItemType *item, Field_enumerator *enumerator)
{
  if constexpr (std::is_invocable_v<decltype(&ItemType::walk), ItemType *,
                                  decltype(&Item::enumerate_field_refs_processor),
                                  Field_enumerator *, unsigned>)
    item->walk(&Item::enumerate_field_refs_processor, enumerator, 0);
  else
    item->walk(&Item::enumerate_field_refs_processor, false, enumerator);
}

static void inspect_item_for_invisible_fields(
    Item *item, Invisible_field_enumerator &enumerator)
{
  if (item && !enumerator.found())
    walk_field_refs(item, &enumerator);
}

static bool query_references_invisible_fields(THD *thd)
{
  Invisible_field_enumerator enumerator(thd);

  for (SELECT_LEX *sl= thd->lex->all_selects_list; sl && !enumerator.found();
       sl= sl->next_select_in_list())
  {
    List_iterator_fast<Item> items(sl->item_list);
    Item *item;
    while ((item= items++))
      inspect_item_for_invisible_fields(item, enumerator);

    inspect_item_for_invisible_fields(sl->where, enumerator);
    inspect_item_for_invisible_fields(sl->having, enumerator);

    for (ORDER *order= sl->group_list.first; order; order= order->next)
      inspect_item_for_invisible_fields(*order->item, enumerator);
    for (ORDER *order= sl->order_list.first; order; order= order->next)
      inspect_item_for_invisible_fields(*order->item, enumerator);

    List_iterator_fast<Window_spec> windows(sl->window_specs);
    Window_spec *window;
    while ((window= windows++))
    {
      for (ORDER *order= window->partition_list->first; order;
           order= order->next)
        inspect_item_for_invisible_fields(*order->item, enumerator);
      for (ORDER *order= window->order_list->first; order;
           order= order->next)
        inspect_item_for_invisible_fields(*order->item, enumerator);
    }

    for (TABLE_LIST *tbl= sl->get_table_list(); tbl; tbl= tbl->next_local)
      inspect_item_for_invisible_fields(tbl->on_expr, enumerator);
  }

  return enumerator.found();
}

static std::string query_code(THD *thd)
{
  const std::string sql(thd->query(), thd->query_length());
  const bool ansi_quotes= thd->variables.sql_mode & MODE_ANSI_QUOTES;
  std::string code;
  size_t i= 0;
  while (i < sql.size())
  {
    const bool literal= sql[i] == '\'' || (sql[i] == '"' && !ansi_quotes);
    size_t end;
    const myduck::SqlRegionType region= myduck::scan_sql_region(
        sql, i, literal && thd->backslash_escapes(), end);
    if (region == myduck::SqlRegionType::COMMENT &&
        sql.compare(i, 3, "/*!") && sql.compare(i, 4, "/*M!"))
      code+= ' ';
    else if (region == myduck::SqlRegionType::QUOTED)
      code+= literal ? std::string(" ") : sql.substr(i + 1, end - i - 2);
    else
    {
      code+= sql[i++];
      continue;
    }
    i= end;
  }
  std::transform(code.begin(), code.end(), code.begin(),
                 [](unsigned char c) { return (char) std::tolower(c); });
  return code;
}

static const char *const code_space= " \t\r\n\v\f";

static bool in_a_name(char c)
{
  return std::isalnum((unsigned char) c) || c == '_' || c == '$' ||
         (unsigned char) c >= 0x80;
}

static bool calls(const std::string &code, const char *name,
                  const char *first_word= nullptr)
{
  const size_t length= strlen(name);
  for (size_t at= code.find(name); at != std::string::npos;
       at= code.find(name, at + 1))
  {
    if (at && in_a_name(code[at - 1]))
      continue;
    size_t next= code.find_first_not_of(code_space, at + length);
    if (next == std::string::npos || code[next] != '(')
      continue;
    if (!first_word)
      return true;
    next= code.find_first_not_of(code_space, next + 1);
    if (next == std::string::npos ||
        code.compare(next, strlen(first_word), first_word))
      continue;
    next+= strlen(first_word);
    if (next >= code.size() || !in_a_name(code[next]))
      return true;
  }
  return false;
}

static bool query_mentions(THD *thd, std::initializer_list<const char *> names)
{
  const std::string code= query_code(thd);
  for (const char *name : names)
    if (calls(code, name))
      return true;
  return false;
}

static bool query_names_days(THD *thd)
{
  return thd->variables.lc_time_names != &my_locale_en_US &&
         query_mentions(thd, {"date_format", "from_unixtime", "dayname",
                              "monthname"});
}

static bool query_extracts_week(THD *thd)
{
  return calls(query_code(thd), "extract", "week");
}

static bool time_zone_has_fixed_offset(THD *thd)
{
  const std::string zone= myduck::get_timezone_according_thd(thd);
  return zone == "UTC" || !zone.compare(0, 3, "GMT") ||
         !zone.compare(0, 4, "Etc/");
}

static bool is_function(Item_func *function, const char *name)
{
  return !strcmp(function->func_name(), name);
}

static bool prints_fixed_scale(Item_func *function)
{
  if (function->cmp_type() != DECIMAL_RESULT)
    return false;
  if (is_function(function, "decimal_typecast"))
    return true;
  if (!is_function(function, "round") && !is_function(function, "truncate"))
    return false;
  if (function->argument_count() != 2)
    return false;
  Item *scale= function->arguments()[1];
  return scale->const_item() && !scale->is_expensive() && scale->val_int() == 1;
}

static bool shows_other_digits(Item *item, bool shown_as_is= true)
{
  item= item->real_item();
  if (item->type() == Item::FUNC_ITEM)
  {
    auto *function= static_cast<Item_func *>(item);
    if (item->type_handler() == &type_handler_bool ||
        (shown_as_is && prints_fixed_scale(function)))
      return false;
  }
  if (item->cmp_type() == REAL_RESULT &&
      !(item->type() == Item::FUNC_ITEM &&
        (is_function(static_cast<Item_func *>(item), "if") ||
         is_function(static_cast<Item_func *>(item), "ifnull") ||
         is_function(static_cast<Item_func *>(item), "coalesce"))))
    return true;
  if (item->type() == Item::SUM_FUNC_ITEM)
  {
    auto *sum= static_cast<Item_sum *>(item);
    if (sum->sum_func() == Item_sum::AVG_FUNC ||
        sum->sum_func() == Item_sum::AVG_DISTINCT_FUNC)
      return true;
    for (uint i= 0; i < sum->get_arg_count(); i++)
      if (shows_other_digits(sum->get_arg(i), false))
        return true;
    return false;
  }
  if (item->type() != Item::FUNC_ITEM)
    return false;
  auto *function= static_cast<Item_func *>(item);
  if (is_function(function, "/"))
    return true;
  const bool chooses= is_function(function, "if") ||
                      is_function(function, "ifnull") ||
                      is_function(function, "coalesce");
  for (uint i= is_function(function, "if"); i < function->argument_count(); i++)
    if (shows_other_digits(function->arguments()[i], shown_as_is && chooses))
      return true;
  return false;
}

static bool prints_fraction(Item *item)
{
  item= item->real_item();
  const enum_field_types type= item->field_type();
  return (type == MYSQL_TYPE_TIME || type == MYSQL_TYPE_DATETIME ||
          type == MYSQL_TYPE_TIMESTAMP) &&
         item->decimals > 0;
}

static bool writes_fraction(Item_func_or_sum *function, Item **arguments,
                            uint count)
{
  if (function->cmp_type() != STRING_RESULT)
    return false;
  for (uint i= 0; i < count; i++)
    if (prints_fraction(arguments[i]))
      return true;
  return false;
}

static bool unites_time_with_text(SELECT_LEX *sl)
{
  SELECT_LEX *first= sl->master_unit()->first_select();
  if (sl == first)
    return false;
  List_iterator_fast<Item> items(sl->item_list), others(first->item_list);
  Item *item, *other;
  while ((item= items++) && (other= others++))
    if ((prints_fraction(item) && other->cmp_type() == STRING_RESULT) ||
        (prints_fraction(other) && item->cmp_type() == STRING_RESULT))
      return true;
  return false;
}

static bool compares_as_the_same_text(Item *item)
{
  item= item->real_item();
  if (item->type() == Item::NULL_ITEM)
    return true;
  const bool constant= item->type() == Item::CONST_ITEM;
  Field *column= item->type() == Item::FIELD_ITEM
                     ? static_cast<Item_field *>(item)->field
                     : nullptr;
  if (column && column->table->s->tmp_table != NO_TMP_TABLE)
    return false;
  switch (item->field_type())
  {
  case MYSQL_TYPE_TINY:
  case MYSQL_TYPE_SHORT:
  case MYSQL_TYPE_INT24:
  case MYSQL_TYPE_LONG:
  case MYSQL_TYPE_LONGLONG:
    return (constant && item->type_handler() != &type_handler_bool) ||
           (column && !(column->flags & ZEROFILL_FLAG));
  case MYSQL_TYPE_STRING:
  case MYSQL_TYPE_VARCHAR:
  case MYSQL_TYPE_VAR_STRING:
  case MYSQL_TYPE_TINY_BLOB:
  case MYSQL_TYPE_BLOB:
  case MYSQL_TYPE_MEDIUM_BLOB:
  case MYSQL_TYPE_LONG_BLOB:
    break;
  default:
    return false;
  }
  if (item->collation.collation == &my_charset_bin)
    return false;
  if (column)
    return column->real_type() != MYSQL_TYPE_ENUM &&
           column->real_type() != MYSQL_TYPE_SET;
  if (constant)
    return true;
  if (item->type() != Item::FUNC_ITEM)
    return false;
  auto *function= static_cast<Item_func *>(item);
  bool known= false;
  for (const char *name : {"lcase", "ucase", "trim", "ltrim", "rtrim", "left",
                           "right", "substr", "concat", "concat_ws", "replace",
                           "substring_index"})
    known|= is_function(function, name);
  if (!known)
    return false;
  for (uint i= 0; i < function->argument_count(); i++)
    if (!compares_as_the_same_text(function->arguments()[i]))
      return false;
  return true;
}

static bool reads_escaped_json(Item_func *function)
{
  THD *thd= current_thd;
  if (strncmp(function->func_name(), "json_", 5) || !function->argument_count() ||
      !memchr(thd->query(), '\\', thd->query_length()))
    return false;
  Item *document= function->arguments()[0]->real_item();
  return document->type() == Item::CONST_ITEM &&
         document->cmp_type() == STRING_RESULT;
}

static bool uses_json_path_of_mariadb(Item_func *function)
{
  const char *name= function->func_name();
  if (strcmp(name, "json_value") && strcmp(name, "json_extract"))
    return false;
  if (function->argument_count() != 2)
    return true;
  Item *path= function->arguments()[1]->real_item();
  if (path->type() == Item::NULL_ITEM)
    return false;
  if (path->type() != Item::CONST_ITEM || path->cmp_type() != STRING_RESULT)
    return true;
  StringBuffer<64> buffer;
  const String *value= path->val_str(&buffer);
  return !value || !myduck::is_simple_json_path(
                       std::string(value->ptr(), value->length()));
}

static bool has_short_year(Item *item)
{
  item= item->real_item();
  if (item->type() != Item::CONST_ITEM || item->cmp_type() != STRING_RESULT)
    return false;
  StringBuffer<64> buffer;
  const String *value= item->val_str(&buffer);
  if (!value)
    return false;
  uint at= 0;
  auto digits= [&]() {
    const uint from= at;
    while (at < value->length() &&
           my_isdigit(&my_charset_latin1, value->ptr()[at]))
      at++;
    return at - from;
  };
  auto separator= [&]() {
    return at < value->length() && value->ptr()[at] &&
           strchr("-/.", value->ptr()[at++]);
  };
  const uint year= digits();
  if (year != 1 && year != 2)
    return false;
  if (!separator())
    return false;
  const uint month= digits();
  return (month == 1 || month == 2) && separator() && digits();
}

static bool reads_two_digit_year(Item_func *function)
{
  bool temporal= false, short_year= false;
  for (uint i= 0; i < function->argument_count(); i++)
  {
    Item *argument= function->arguments()[i];
    temporal|= argument->cmp_type() == TIME_RESULT;
    short_year|= has_short_year(argument);
  }
  return temporal && short_year;
}

static bool is_a_date(Item *item)
{
  return item->cmp_type() == TIME_RESULT &&
         item->field_type() != MYSQL_TYPE_TIME;
}

static bool formats_differently(Item_func *function)
{
  if (!is_a_date(function->arguments()[0]))
    return true;
  Item *format= function->arguments()[1];
  if (!format->const_item() || format->is_expensive())
    return true;
  StringBuffer<64> buffer;
  const String *value= format->val_str(&buffer);
  if (!value)
    return false;
  for (uint i= 0; i + 1 < value->length(); i++)
    if (value->ptr()[i] == '%')
    {
      i++;
      if (value->ptr()[i] == 'z' || value->ptr()[i] == 'Z')
        return true;
    }
  return false;
}

static bool computes_differently(Item *item, bool fixed_offset,
                                       bool in_text= false)
{
  if (!item)
    return false;
  item= item->real_item();
  auto any= [&](Item **arguments, uint count) {
    for (uint i= 0; i < count; i++)
      if (computes_differently(arguments[i], fixed_offset, in_text))
        return true;
    return false;
  };
  if (item->type() == Item::COND_ITEM)
  {
    List_iterator_fast<Item> arguments(
        *static_cast<Item_cond *>(item)->argument_list());
    while (Item *argument= arguments++)
      if (computes_differently(argument, fixed_offset, in_text) ||
          duckdb_condition_differs(argument))
        return true;
    return false;
  }
  if (item->type() == Item::WINDOW_FUNC_ITEM)
    return computes_differently(
        static_cast<Item_window_func *>(item)->window_func(), fixed_offset,
        in_text);
  if (item->type() == Item::SUM_FUNC_ITEM)
  {
    auto *sum= static_cast<Item_sum *>(item);
    if (writes_fraction(
            sum, sum->get_args(),
            sum->sum_func() == Item_sum::GROUP_CONCAT_FUNC
                ? static_cast<Item_func_group_concat *>(sum)->get_count_field()
                : sum->get_arg_count()))
      return true;
    for (uint i= 0; i < sum->get_arg_count(); i++)
      if (computes_differently(sum->get_arg(i), fixed_offset, in_text) ||
          ((sum->sum_func() == Item_sum::MIN_FUNC ||
            sum->sum_func() == Item_sum::MAX_FUNC) &&
           duckdb_extremes_differ(sum->get_arg(i))) ||
          (sum->sum_func() == Item_sum::GROUP_CONCAT_FUNC &&
           duckdb_sorts_differently(sum->get_arg(i))))
        return true;
    return false;
  }
  if (item->type() != Item::FUNC_ITEM)
    return false;
  auto *function= static_cast<Item_func *>(item);
  const LEX_CSTRING name= function->func_name_cstring();
  const bool adds= !strcmp(name.str, "date_add_interval");
  if (function->field_type() == MYSQL_TYPE_TIME &&
      (adds || !strcmp(name.str, "addtime") || !strcmp(name.str, "subtime")))
    return true;
  if (adds && function->arguments()[0]->field_type() == MYSQL_TYPE_TIME)
    return true;
  if (adds && (!fixed_offset || in_text) &&
      function->arguments()[0]->field_type() == MYSQL_TYPE_TIMESTAMP &&
      static_cast<Item_date_add_interval *>(function)->date_sub_interval &&
      query_mentions(current_thd, {"date_sub", "subdate"}))
    return true;
  if (duckdb_compares_differently(function))
    return true;
  if (!strcmp(name.str, "json_contains"))
    return true;
  if (reads_escaped_json(function) || uses_json_path_of_mariadb(function))
    return true;
  if (reads_two_digit_year(function))
    return true;
  if (strcmp(name.str, "date_format") && strcmp(name.str, "dayname") &&
      strcmp(name.str, "monthname") &&
      writes_fraction(function, function->arguments(),
                      function->argument_count()))
    return true;
  if (!strcmp(name.str, "extract") &&
      static_cast<Item_extract *>(function)->int_type == INTERVAL_WEEK &&
      !is_a_date(function->arguments()[0]))
    return true;
  if ((!strcmp(name.str, "greatest") || !strcmp(name.str, "least")) &&
      function->maybe_null())
    for (uint i= 0; i < function->argument_count(); i++)
      if (function->arguments()[i]->field_type() == MYSQL_TYPE_TIME)
        return true;
  if (!strcmp(name.str, "date_format") && formats_differently(function))
    return true;
  if (!strcmp(name.str, "strcmp") &&
      !(compares_as_the_same_text(function->arguments()[0]) &&
        compares_as_the_same_text(function->arguments()[1])))
    return true;
  if (!strcmp(name.str, "concat") || !strcmp(name.str, "concat_ws") ||
      !strcmp(name.str, "cast_as_char"))
    for (uint i= 0; i < function->argument_count(); i++)
      if (shows_other_digits(function->arguments()[i]))
        return true;
  in_text= in_text || (function->cmp_type() == STRING_RESULT &&
                       strcmp(name.str, "date_format"));
  return any(function->arguments(), function->argument_count());
}

static bool computes_differently(const SQL_I_List<ORDER> *list,
                                       bool fixed_offset)
{
  for (ORDER *order= list ? list->first : nullptr; order; order= order->next)
    if (computes_differently(*order->item, fixed_offset))
      return true;
  return false;
}

static const Field_enum *enum_sort_key(Item *item)
{
  item= item->real_item();
  if (item->type() != Item::FIELD_ITEM || !duckdb_sorts_differently(item))
    return nullptr;
  Field *field= static_cast<Item_field *>(item)->field;
  return field->real_type() == MYSQL_TYPE_ENUM
             ? static_cast<const Field_enum *>(field)
             : nullptr;
}

static bool sorts_differently(const SQL_I_List<ORDER> *list,
                              bool enums_by_position= false)
{
  for (ORDER *order= list ? list->first : nullptr; order; order= order->next)
    if (duckdb_sorts_differently(*order->item) &&
        !(enums_by_position && enum_sort_key(*order->item)))
      return true;
  return false;
}

static SELECT_LEX *select_sorted_by_position(THD *thd, SELECT_LEX *sl)
{
  if (thd->lex->sql_command != SQLCOM_SELECT || thd->lex->unit.is_unit_op() ||
      sl != thd->lex->first_select_lex())
    return nullptr;
  for (ORDER *order= sl->order_list.first; order; order= order->next)
    if (enum_sort_key(*order->item))
      return sl;
  return nullptr;
}

static void parse_once(THD *thd, const std::string &query,
                       duckdb::unique_ptr<duckdb::SQLStatement> &statement)
{
  if (!statement)
    statement= myduck::parse_mariadb_statement(
        myduck::get_thd_context(thd)->bind_connection(
            thd, thd->db.str ? std::string(thd->db.str, thd->db.length)
                             : std::string()),
        query);
}

static bool rewrite_datetime_texts(
    THD *thd, const std::string &query, const Duckdb_datetime_texts &texts,
    duckdb::unique_ptr<duckdb::SQLStatement> &statement)
{
  if (texts.against_dates.empty())
    return true;
  for (const std::string &text : texts.against_dates)
    if (texts.elsewhere.count(text))
      return false;
  parse_once(thd, query, statement);
  return myduck::compare_dates_with_datetimes(*statement,
                                              texts.against_dates);
}

static bool sort_enums_by_position(
    THD *thd, const std::string &query, SELECT_LEX *sl,
    duckdb::unique_ptr<duckdb::SQLStatement> &statement)
{
  parse_once(thd, query, statement);
  size_t index= 0;
  for (ORDER *order= sl->order_list.first; order;
       order= order->next, index++)
  {
    const Field_enum *field= enum_sort_key(*order->item);
    if (!field)
      continue;
    const TYPELIB *labels= duckdb_enum_labels(field);
    duckdb::vector<duckdb::Value> values{duckdb::Value("")};
    for (uint i= 0; i < labels->count; i++)
      values.emplace_back(
          std::string(labels->type_names[i], labels->type_lengths[i]));
    if (!myduck::sort_by_position(*statement, index, std::move(values)))
      return false;
  }
  return true;
}

static void split_conjunction(Item *cond, std::vector<Item *> &parts);
static std::unordered_set<const Item *> conditions_left_to_scan(THD *thd);

static bool condition_computes_differently(
    Item *condition, bool fixed_offset,
    const std::unordered_set<const Item *> &scanned)
{
  std::vector<Item *> parts;
  split_conjunction(condition, parts);
  return std::any_of(parts.begin(), parts.end(), [&](Item *part) {
    return !scanned.count(part) &&
           (computes_differently(part, fixed_offset) ||
            duckdb_condition_differs(part));
  });
}

static bool joins_differently(
    List<TABLE_LIST> &tables, bool fixed_offset,
    const std::unordered_set<const Item *> &scanned)
{
  List_iterator<TABLE_LIST> li(tables);
  while (TABLE_LIST *tbl= li++)
    if (condition_computes_differently(tbl->on_expr, fixed_offset, scanned) ||
        (tbl->nested_join &&
         joins_differently(tbl->nested_join->join_list, fixed_offset, scanned)))
      return true;
  return false;
}

static bool query_computes_differently(THD *thd, bool fixed_offset,
                                       const SELECT_LEX *by_position= nullptr,
                                       Duckdb_datetime_texts *texts= nullptr)
{
  const Duckdb_datetime_collection collection(texts);
  bool joins_engines= false;
  for (TABLE_LIST *tbl= thd->lex->query_tables; tbl; tbl= tbl->next_global)
    joins_engines|= tbl->table && !tbl->derived && !tbl->view &&
                    tbl->table->file->ht != duckdb_hton &&
                    (tbl != thd->lex->query_tables ||
                     thd->lex->sql_command == SQLCOM_SELECT);
  const Duckdb_collation_check collations(joins_engines);
  const std::unordered_set<const Item *> scanned= conditions_left_to_scan(thd);
  for (SELECT_LEX *sl= thd->lex->all_selects_list; sl;
       sl= sl->next_select_in_list())
  {
    if (unites_time_with_text(sl))
      return true;
    List_iterator_fast<Item> items(sl->item_list);
    while (Item *item= items++)
      if (computes_differently(item, fixed_offset))
        return true;
    if (condition_computes_differently(sl->where, fixed_offset, scanned) ||
        condition_computes_differently(sl->having, fixed_offset, scanned) ||
        computes_differently(&sl->group_list, fixed_offset) ||
        computes_differently(&sl->order_list, fixed_offset) ||
        duckdb_subquery_compares_differently(sl) ||
        sorts_differently(&sl->order_list, sl == by_position) ||
        joins_differently(sl->top_join_list, fixed_offset, scanned))
      return true;
    List_iterator_fast<Window_spec> windows(sl->window_specs);
    while (Window_spec *window= windows++)
      if (computes_differently(window->partition_list, fixed_offset) ||
          computes_differently(window->order_list, fixed_offset) ||
          sorts_differently(window->order_list))
        return true;
  }
  SELECT_LEX *global= thd->lex->unit.global_parameters();
  return global && sorts_differently(&global->order_list, global == by_position);
}

bool duckdb_dml_differs_from_mariadb(THD *thd)
{
  const bool fixed_offset= time_zone_has_fixed_offset(thd);
  if (query_names_days(thd) || query_extracts_week(thd) ||
      query_computes_differently(thd, fixed_offset) ||
      (thd->lex->param_list.elements &&
       (query_code(thd).find('?') != std::string::npos ||
        std::string(thd->query(), thd->query_length()).find('\\') !=
            std::string::npos ||
        myduck::mariadb_query_has_lexical_mismatch(thd, thd->query(),
                                                   thd->query_length()))))
    return true;
  List_iterator_fast<Item> fields(thd->lex->first_select_lex()->item_list);
  List_iterator_fast<Item> values(thd->lex->value_list);
  while (Item *value= values++)
  {
    Item *field= fields++;
    if (field && field->cmp_type() == STRING_RESULT && prints_fraction(value))
      return true;
    if (computes_differently(value, fixed_offset,
                             !field || field->cmp_type() == STRING_RESULT))
      return true;
  }
  return false;
}

static bool query_has_explicit_system_time(THD *thd)
{
  for (TABLE_LIST *tbl= thd->lex->query_tables; tbl; tbl= tbl->next_global)
    if (tbl->vers_conditions.was_set() ||
        (tbl->table && tbl->table->versioned() &&
         thd->variables.vers_asof_timestamp.type != SYSTEM_TIME_UNSPECIFIED))
      return true;
  return false;
}

static bool query_has_views(THD *thd)
{
  for (TABLE_LIST *tbl= thd->lex->query_tables; tbl; tbl= tbl->next_global)
    if (tbl->is_view())
      return true;
  return false;
}

static bool has_supported_field_layout(TABLE *table,
                                       bool allow_trailing_invisible)
{
  bool found_invisible= false;

  for (Field **field= table->field; *field; field++)
  {
    if ((*field)->invisible == VISIBLE)
    {
      if (found_invisible)
        return false;
    }
    else
    {
      if (!allow_trailing_invisible)
        return false;
      found_invisible= true;
    }
  }

  return true;
}

static TABLE_LIST *first_source_table(THD *thd)
{
  TABLE_LIST *first= thd->lex->query_tables;
  return first && thd->lex->sql_command == SQLCOM_INSERT_SELECT
             ? first->next_global
             : first;
}

static bool is_source_table(const TABLE_LIST *table)
{
  return table->table && !table->derived && !table->parent_l &&
         !table->prelocking_placeholder;
}

/**
  Check whether the tables of a statement can be read by DuckDB.

  Returns true if at least one of them is a DuckDB table.  Non-DuckDB tables
  are collected in @p external_tables so they can be registered with the
  replacement-scan mechanism before executing the DuckDB query.
*/

static bool can_pushdown_to_duckdb(THD *thd,
                                   std::vector<std::string> &external_tables,
                                   bool &has_duckdb_table,
                                   bool allow_trailing_invisible)
{
  for (TABLE_LIST *tbl= first_source_table(thd); tbl; tbl= tbl->next_global)
  {
    if (!is_source_table(tbl))
      continue;

    if (tbl->table->file->ht == duckdb_hton)
      has_duckdb_table= true;
    else
    {
      if (!has_supported_field_layout(tbl->table,
                                      allow_trailing_invisible))
        return false;
      external_tables.emplace_back(tbl->table_name.str);
    }
  }

  return has_duckdb_table;
}

/* ----- Factory functions ----- */

static bool is_query_token(const std::string &sql, size_t start, size_t length)
{
  static const char select_kw[]= "select";
  static const char with_kw[]= "with";
  const char *keyword= length == 6 ? select_kw : length == 4 ? with_kw : nullptr;
  if (!keyword)
    return false;
  for (size_t i= 0; i < length; i++)
    if (tolower((unsigned char) sql[start + i]) != keyword[i])
      return false;
  return true;
}

static bool extract_source_query(THD *thd, std::string &source)
{
  if (myduck::mariadb_query_has_lexical_mismatch(
          thd, thd->query(), thd->query_length()))
    return false;
  const std::string sql(thd->query(), thd->query_length());
  const bool strip_prefix= thd->lex->sql_command == SQLCOM_INSERT_SELECT;
  const bool backslash_escapes= thd->backslash_escapes();
  size_t i= 0;
  int depth= 0;

  while (i < sql.size())
  {
    unsigned char c= (unsigned char) sql[i];
    if (isspace(c))
    {
      i++;
      continue;
    }
    size_t end;
    myduck::SqlRegionType region= myduck::scan_sql_region(
        sql, i, backslash_escapes &&
                    (c == '\'' ||
                     (c == '"' && !(thd->variables.sql_mode & MODE_ANSI_QUOTES))),
        end);
    if (region == myduck::SqlRegionType::UNTERMINATED)
      return false;
    if (region == myduck::SqlRegionType::COMMENT)
    {
      i= end;
      continue;
    }
    if (region == myduck::SqlRegionType::QUOTED)
    {
      if (!strip_prefix && depth == 0)
        return false;
      i= end;
      continue;
    }
    if (c == '(')
    {
      depth++;
      i++;
      continue;
    }
    if (c == ')')
    {
      if (depth == 0)
        return false;
      depth--;
      i++;
      continue;
    }
    if (isalpha(c) || c == '_' || c >= 0x80)
    {
      size_t start= i++;
      while (i < sql.size())
      {
        unsigned char token_char= (unsigned char) sql[i];
        if (!isalnum(token_char) && token_char != '_' && token_char != '$' &&
            token_char < 0x80)
          break;
        i++;
      }
      bool query_token= (depth == 0 || !strip_prefix) &&
                        is_query_token(sql, start, i - start);
      if (!strip_prefix)
      {
        if (!query_token)
          return false;
        source= sql;
        return true;
      }
      if (query_token)
      {
        source= sql.substr(start);
        return true;
      }
      continue;
    }
    if (!strip_prefix && depth == 0)
      return false;
    i++;
  }
  return false;
}

static bool has_duckdb_insert_target(THD *thd)
{
  if (thd->lex->sql_command != SQLCOM_INSERT_SELECT)
    return false;
  TABLE_LIST *target= thd->lex->query_tables;
  return !target || !target->table || target->table->file->ht == duckdb_hton;
}

static bool reads_locked_insert_target(THD *thd)
{
  const TABLE_LIST *target= thd->lex->query_tables;
  if (!target || !target->table || target->table->file->has_transactions())
    return false;
  auto is_written= [target](const TABLE_LIST *table) {
    return table == target || table->parent_l == target;
  };
  for (const TABLE_LIST *read= target->next_global; read;
       read= read->next_global)
  {
    if (is_written(read) || !read->table || read->derived)
      continue;
    for (const TABLE_LIST *written= target; written;
         written= written->next_global)
      if (is_written(written) && written->table &&
          written->table->s == read->table->s)
        return true;
  }
  return false;
}

static bool has_unsupported_insert_select_clauses(THD *thd)
{
  return thd->lex->sql_command == SQLCOM_INSERT_SELECT &&
         (thd->lex->duplicates == DUP_UPDATE || thd->lex->has_returning() ||
          reads_locked_insert_target(thd));
}

template <typename ItemType>
static bool user_variable_walk(ItemType *item, Item_processor processor, void *arg)
{
  if constexpr (std::is_invocable_v<decltype(&ItemType::walk), ItemType *,
                                  Item_processor, void *, unsigned>)
    return item->walk(processor, arg, 0);
  else
    return item->walk(processor, false, arg);
}

static bool user_variable_temporal_comparison(Item *text_item, Item *temporal)
{
  text_item= text_item->real_item();
  if (text_item->type() != Item::FUNC_ITEM ||
      static_cast<Item_func *>(text_item)->functype() != Item_func::GUSERVAR_FUNC ||
      !text_item->fixed() || !text_item->const_item())
    return false;
  String buffer;
  auto *text= text_item->val_str(&buffer);
  if (text_item->null_value)
    return true;
  if (!text || text->charset() == &my_charset_bin)
    return false;
  std::string value(text->ptr(), text->length());
  auto type= temporal->type_handler()->field_type();
  bool time= type == MYSQL_TYPE_TIME || type == MYSQL_TYPE_TIME2;
  bool date= type == MYSQL_TYPE_DATE || type == MYSQL_TYPE_NEWDATE;
  if (!time && !date && type != MYSQL_TYPE_DATETIME &&
      type != MYSQL_TYPE_DATETIME2 && type != MYSQL_TYPE_TIMESTAMP &&
      type != MYSQL_TYPE_TIMESTAMP2)
    return false;
  size_t base= time ? 8 : 10;
  if (!time && !date && value.size() > 10)
    base= 19;
  if (value.size() != base &&
      (date || value.size() <= base + 1 || value.size() > base + 7 ||
       value[base] != '.'))
    return false;
  for (size_t i= 0; i < value.size(); i++)
  {
    char separator= !time && (i == 4 || i == 7) ? '-' :
        !time && i == 10 ? ' ' :
        ((time && (i == 2 || i == 5)) ||
         (!time && (i == 13 || i == 16))) ? ':' :
        i == base ? '.' : 0;
    if (separator ? value[i] != separator : value[i] < '0' || value[i] > '9')
      return false;
  }
  if (!time && (value.compare(0, 4, "0000") == 0 ||
                value.compare(5, 2, "00") == 0 || value.compare(8, 2, "00") == 0))
    return false;
  if (time || base == 19)
  {
    size_t clock= time ? 0 : 11;
    if ((value[clock] - '0') * 10 + value[clock + 1] - '0' >= 24 ||
        (value[clock + 3] - '0') * 10 + value[clock + 4] - '0' >= 60 ||
        (value[clock + 6] - '0') * 10 + value[clock + 7] - '0' >= 60)
      return false;
  }
  auto target= time ? duckdb::LogicalType::TIME :
      date ? duckdb::LogicalType::DATE : duckdb::LogicalType::TIMESTAMP;
  return static_cast<bool>(duckdb::Value(value).DefaultTryCastAs(target));
}

static bool user_variable_comparison_types(Item *left, Item *right)
{
  auto a= left->result_type();
  auto b= right->result_type();
  bool left_temporal= left->cmp_type() == TIME_RESULT;
  bool right_temporal= right->cmp_type() == TIME_RESULT;
  if (left_temporal && b == STRING_RESULT && !right_temporal)
    return user_variable_temporal_comparison(right, left);
  if (right_temporal && a == STRING_RESULT && !left_temporal)
    return user_variable_temporal_comparison(left, right);
  if (a == b)
    return a != STRING_RESULT ||
        ((left->collation.collation == &my_charset_bin) ==
         (right->collation.collation == &my_charset_bin));
  if (a == STRING_RESULT && b == TIME_RESULT)
    return user_variable_temporal_comparison(left, right);
  if (b == STRING_RESULT && a == TIME_RESULT)
    return user_variable_temporal_comparison(right, left);
  return a != STRING_RESULT && a != TIME_RESULT && b != STRING_RESULT &&
      b != TIME_RESULT;
}

struct User_variable_items
{
  bool safe= true;
  std::vector<Item_func_get_user_var *> reads;

  void inspect_root(Item *item, unsigned depth= 0)
  {
    inspect(item, depth);
    if (!item || !safe)
      return;
    item= item->real_item();
    if (item->type() == Item::SUM_FUNC_ITEM)
      return;
    Item::vcol_func_processor_result result;
    if (user_variable_walk(item, &Item::check_vcol_func_processor, &result) ||
        (result.errors & ~(VCOL_FIELD_REF | VCOL_NON_DETERMINISTIC)) ||
        user_variable_walk(item, &Item::is_expensive_processor, nullptr))
      safe= false;
  }

  void inspect(Item *item, unsigned depth= 0)
  {
    if (!item || !safe)
      return;
    if (depth >= 128)
    {
      safe= false;
      return;
    }
    item= item->real_item();
    if (item->type() == Item::FUNC_ITEM)
    {
      auto *function= static_cast<Item_func *>(item);
      if (function->functype() == Item_func::GUSERVAR_FUNC)
      {
        auto *variable= static_cast<Item_func_get_user_var *>(function);
        safe= safe && variable->fixed() && variable->const_item();
        reads.push_back(variable);
        return;
      }
      switch (function->functype())
      {
      case Item_func::UNKNOWN_FUNC:
      case Item_func::EQ_FUNC:
      case Item_func::EQUAL_FUNC:
      case Item_func::NE_FUNC:
      case Item_func::LT_FUNC:
      case Item_func::LE_FUNC:
      case Item_func::GE_FUNC:
      case Item_func::GT_FUNC:
      case Item_func::ISNULL_FUNC:
      case Item_func::ISNOTNULL_FUNC:
      case Item_func::BETWEEN:
      case Item_func::IN_FUNC:
      case Item_func::NOT_FUNC:
      case Item_func::NEG_FUNC:
      case Item_func::XOR_FUNC:
      case Item_func::DATE_FUNC:
        break;
      default:
        safe= false;
      }
      if (function->functype() == Item_func::UNKNOWN_FUNC)
      {
        static const char *const pure_functions[]= {
            "+", "-", "*", "/", "%", "div", "mod", "&", "|", "^", "~",
            "concat", "concat_ws", "coalesce", "ifnull", "nullif", "if",
            "hex", "length", "octet_length", "char_length",
            "lower", "upper", "lcase", "ucase", "abs", "round", "floor",
            "ceiling", "least", "greatest"};
        bool known= false;
        for (auto name : pure_functions)
          known|= !strcmp(function->func_name(), name);
        if (!known)
          safe= false;
      }
      Item::vcol_func_processor_result result;
      if (function->check_vcol_func_processor(&result) || result.errors)
        safe= false;
      auto first_variable= reads.size();
      for (uint i= 0; i < function->argument_count(); i++)
        inspect(function->arguments()[i], depth + 1);
      if (safe && reads.size() != first_variable)
      {
        auto kind= function->functype();
        if (kind == Item_func::DATE_FUNC && function->argument_count() == 1 &&
            function->arguments()[0]->cmp_type() != TIME_RESULT &&
            !user_variable_temporal_comparison(function->arguments()[0], function))
          safe= false;
        auto name= function->func_name();
        bool casefold= !strcmp(name, "lower") || !strcmp(name, "upper") ||
            !strcmp(name, "lcase") || !strcmp(name, "ucase");
        bool string_input= casefold || !strcmp(name, "length") ||
            !strcmp(name, "octet_length") || !strcmp(name, "char_length");
        bool choice= !strcmp(name, "if");
        bool uniform= choice || !strcmp(name, "coalesce") ||
            !strcmp(name, "ifnull") || !strcmp(name, "nullif") ||
            !strcmp(name, "least") || !strcmp(name, "greatest");
        bool comparison= kind == Item_func::EQ_FUNC ||
            kind == Item_func::EQUAL_FUNC || kind == Item_func::NE_FUNC ||
            kind == Item_func::LT_FUNC || kind == Item_func::LE_FUNC ||
            kind == Item_func::GE_FUNC || kind == Item_func::GT_FUNC ||
            kind == Item_func::BETWEEN || kind == Item_func::IN_FUNC;
        bool arithmetic= !strcmp(name, "+") || !strcmp(name, "-") ||
            !strcmp(name, "*") || !strcmp(name, "/") || !strcmp(name, "%") ||
            !strcmp(name, "div") || !strcmp(name, "mod") ||
            !strcmp(name, "&") || !strcmp(name, "|") || !strcmp(name, "^") ||
            !strcmp(name, "~") || !strcmp(name, "abs") ||
            !strcmp(name, "round") || !strcmp(name, "floor") ||
            !strcmp(name, "ceiling") || kind == Item_func::XOR_FUNC ||
            kind == Item_func::NEG_FUNC || kind == Item_func::NOT_FUNC;
        for (uint i= 0; i < function->argument_count(); i++)
        {
          auto type= function->arguments()[i]->result_type();
          if ((arithmetic &&
               (type == STRING_RESULT ||
                (type == INT_RESULT && function->arguments()[i]->unsigned_flag))) ||
              (string_input && i == 0 &&
               (type != STRING_RESULT ||
                ((casefold || !strcmp(name, "char_length")) &&
                 function->arguments()[i]->collation.collation == &my_charset_bin))))
            safe= false;
          if (comparison && i > 0 && !user_variable_comparison_types(
                  function->arguments()[0], function->arguments()[i]))
            safe= false;
          if (choice && i == 0 && (type == STRING_RESULT || type == TIME_RESULT))
            safe= false;
          if (uniform && i > (choice ? 1U : 0U))
          {
            auto first= function->arguments()[choice ? 1 : 0]->result_type();
            if ((first != type && (first == STRING_RESULT || first == TIME_RESULT ||
                                  type == STRING_RESULT || type == TIME_RESULT)) ||
                (first == STRING_RESULT && type == STRING_RESULT &&
                 !user_variable_comparison_types(function->arguments()[choice ? 1 : 0],
                                                 function->arguments()[i])))
              safe= false;
          }
        }
      }
    }
    else if (item->type() == Item::COND_ITEM)
    {
      List_iterator_fast<Item> arguments(
          *static_cast<Item_cond *>(item)->argument_list());
      while (Item *argument= arguments++)
      {
        if (argument->result_type() == STRING_RESULT)
          safe= false;
        inspect(argument, depth + 1);
      }
    }
    else if (item->type() == Item::SUM_FUNC_ITEM)
    {
      auto *aggregate= static_cast<Item_sum *>(item);
      switch (aggregate->sum_func())
      {
      case Item_sum::COUNT_FUNC:
      case Item_sum::COUNT_DISTINCT_FUNC:
      case Item_sum::SUM_FUNC:
      case Item_sum::SUM_DISTINCT_FUNC:
      case Item_sum::AVG_FUNC:
      case Item_sum::AVG_DISTINCT_FUNC:
      case Item_sum::MIN_FUNC:
      case Item_sum::MAX_FUNC:
        break;
      default:
        safe= false;
      }
      bool numeric= aggregate->sum_func() == Item_sum::SUM_FUNC ||
          aggregate->sum_func() == Item_sum::SUM_DISTINCT_FUNC ||
          aggregate->sum_func() == Item_sum::AVG_FUNC ||
          aggregate->sum_func() == Item_sum::AVG_DISTINCT_FUNC;
      for (uint i= 0; i < aggregate->argument_count(); i++)
      {
        auto *argument= aggregate->arguments()[i];
        inspect_root(argument, depth + 1);
        if (safe && numeric && (argument->result_type() == STRING_RESULT ||
                        argument->result_type() == TIME_RESULT))
          safe= false;
      }
    }
    else if (item->type() == Item::FIELD_ITEM)
      safe= safe && item->fixed();
    else if (!item->basic_const_item())
      safe= false;
  }
};

static bool constant_value(THD *thd, Item *item, duckdb::Value &value)
{
  switch (item->result_type())
  {
  case INT_RESULT: {
    auto number= item->val_int();
    value= item->unsigned_flag ? duckdb::Value::UBIGINT((ulonglong) number)
                              : duckdb::Value::BIGINT(number);
    break;
  }
  case REAL_RESULT: {
    auto number= item->val_real();
    if (!item->null_value && !std::isfinite(number))
      return false;
    value= duckdb::Value::DOUBLE(number);
    break;
  }
  case DECIMAL_RESULT: {
    my_decimal buffer;
    auto *decimal= item->val_decimal(&buffer);
    if (item->null_value)
      break;
    if (!decimal)
      return false;
    unsigned precision= std::max(decimal->intg + decimal->frac, 1);
    if (precision > 38)
      return false;
    String text;
    auto *number= item->val_str(&text);
    if (!number)
      return false;
    auto converted= duckdb::Value(std::string(number->ptr(), number->length()))
                        .DefaultTryCastAs(duckdb::LogicalType::DECIMAL(
                            precision, decimal->frac));
    if (!converted)
      return false;
    value= std::move(*converted);
    break;
  }
  case STRING_RESULT: {
    String buffer;
    auto *text= item->val_str(&buffer);
    if (item->null_value)
      break;
    if (!text)
      return false;
    if (text->charset() == &my_charset_bin)
      value= duckdb::Value::BLOB_RAW(std::string(text->ptr(), text->length()));
    else
    {
      const auto *charset= item->collation.collation;
      if (charset != thd->variables.collation_connection ||
          (strcmp(charset->cs_name.str, "utf8mb4") &&
           strcmp(charset->cs_name.str, "utf8mb3") &&
           strcmp(charset->cs_name.str, "ascii")) ||
          text->well_formed_length() != text->length())
        return false;
      value= duckdb::Value(std::string(text->ptr(), text->length()));
    }
    break;
  }
  default:
    return false;
  }
  if (item->null_value)
    value= duckdb::Value();
  return !thd->is_error();
}

static bool get_statement_parameters(THD *thd,
                                     std::vector<duckdb::Value> &values)
{
  List_iterator_fast<Item_param> parameters(thd->lex->param_list);
  while (Item_param *parameter= parameters++)
  {
    duckdb::Value value;
    Item *item= parameter;
    if (parameter->has_no_value() || !item->is_evaluable_expression())
      return false;
    if (!parameter->is_null() && item->cmp_type() == TIME_RESULT)
    {
      StringBuffer<MAX_DATE_STRING_REP_LENGTH> buffer;
      const String *text= parameter->val_str(&buffer);
      if (!text)
        return false;
      const auto kind= item->type_handler()->mysql_timestamp_type();
      auto time= duckdb::Value(std::string(text->ptr(), text->length()))
                     .DefaultTryCastAs(
                         kind == MYSQL_TIMESTAMP_DATE ? duckdb::LogicalType::DATE
                         : kind == MYSQL_TIMESTAMP_TIME
                             ? duckdb::LogicalType::TIME
                             : duckdb::LogicalType::TIMESTAMP);
      if (!time)
        return false;
      values.push_back(std::move(*time));
      continue;
    }
    if (!parameter->basic_const_item() ||
        (!parameter->is_null() && !constant_value(thd, parameter, value)) ||
        value.type().id() == duckdb::LogicalTypeId::BLOB)
      return false;
    if (value.type().id() == duckdb::LogicalTypeId::BIGINT && !value.IsNull())
    {
      const int64_t number= duckdb::BigIntValue::Get(value);
      if (number >= INT_MIN32 && number <= INT_MAX32)
        value= duckdb::Value::INTEGER((int32_t) number);
    }
    values.push_back(std::move(value));
  }
  return true;
}

static bool is_parameter(THD *thd, Item *item)
{
  if (!item)
    return false;
  item= item->real_item();
  List_iterator_fast<Item_param> parameters(thd->lex->param_list);
  while (const Item_param *parameter= parameters++)
    if (item == parameter)
      return true;
  return false;
}

static bool has_parameter_with_special_meaning(THD *thd)
{
  auto sorts_by= [thd](const SQL_I_List<ORDER> &keys) {
    for (const ORDER *key= keys.first; key; key= key->next)
      if (is_parameter(thd, *key->item))
        return true;
    return false;
  };
  auto is_special= [&](SELECT_LEX *sl) {
    Item *limit= sl->limit_params.select_limit;
    return sorts_by(sl->group_list) || sorts_by(sl->order_list) ||
           (is_parameter(thd, limit) && limit->is_null());
  };
  for (SELECT_LEX *sl= thd->lex->all_selects_list; sl;
       sl= sl->next_select_in_list())
    if (is_special(sl))
      return true;
  SELECT_LEX *global= thd->lex->unit.global_parameters();
  return global && is_special(global);
}

static void register_external_tables(THD *thd);

static bool
takes_typed_parameters(THD *thd, const duckdb::SQLStatement &statement,
                       const std::vector<duckdb::Value> &values)
{
  struct ExternalTables
  {
    ~ExternalTables() { myduck::clear_external_tables(); }
  } external_tables;
  register_external_tables(thd);
  return myduck::duckdb_takes_typed_parameters(thd, statement, values);
}

static bool bind_parameters(THD *thd, const std::string &query, bool surely,
                            duckdb::unique_ptr<duckdb::SQLStatement> &statement)
{
  if (thd->stmt_arena && thd->stmt_arena->is_stmt_prepare())
    return true;
  if (!surely && (query_mentions(thd, {"name_const"}) ||
                  strcasestr(query.c_str(), "name_const(")))
    return false;
  if (!thd->lex->param_list.elements)
    return true;
  if (has_parameter_with_special_meaning(thd))
    return false;
  try
  {
    parse_once(thd, query, statement);
    if (statement->named_param_map.empty())
      return query.find('\\') == std::string::npos;
    if (!surely)
      return false;
    std::vector<duckdb::Value> values;
    return get_statement_parameters(thd, values) &&
           (std::none_of(values.begin(), values.end(),
                         [](const duckdb::Value &value) {
                           return value.type().id() ==
                                  duckdb::LogicalTypeId::VARCHAR;
                         }) ||
            takes_typed_parameters(thd, *statement, values)) &&
           myduck::bind_statement_parameters(
               *statement->Cast<duckdb::SelectStatement>().node, *statement,
               values);
  }
  catch (...)
  {
    return false;
  }
}

static bool prepare_user_variable_statement(
    THD *thd, const std::string &query,
    duckdb::unique_ptr<duckdb::SQLStatement> &statement)
{
  if (!thd->lex->set_var_list.is_empty() || thd->lex->exchange)
    return false;
  bool side_effects= false;
  for (SELECT_LEX *sl= thd->lex->all_selects_list; sl;
       sl= sl->next_select_in_list())
    side_effects|= (sl->uncacheable & UNCACHEABLE_SIDEEFFECT) != 0;
  if (!side_effects)
    return true;
  if (thd->stmt_arena && !thd->stmt_arena->is_conventional())
    return false;

  try
  {
    User_variable_items variables;
    for (SELECT_LEX *sl= thd->lex->all_selects_list; sl;
         sl= sl->next_select_in_list())
    {
      List_iterator_fast<Item> items(sl->item_list);
      while (Item *item= items++)
        variables.inspect_root(item);
      variables.inspect_root(sl->where);
      variables.inspect_root(sl->having);
      if ((sl->where && sl->where->result_type() == STRING_RESULT) ||
          (sl->having && sl->having->result_type() == STRING_RESULT))
        variables.safe= false;
      variables.inspect_root(sl->limit_params.select_limit);
      variables.inspect_root(sl->limit_params.offset_limit);
      if ((sl->limit_params.select_limit &&
           sl->limit_params.select_limit->result_type() != INT_RESULT) ||
          (sl->limit_params.offset_limit &&
           sl->limit_params.offset_limit->result_type() != INT_RESULT))
        variables.safe= false;
      for (ORDER *order= sl->group_list.first; order; order= order->next)
        variables.inspect_root(*order->item);
      for (ORDER *order= sl->order_list.first; order; order= order->next)
        variables.inspect_root(*order->item);
      List_iterator_fast<Window_spec> windows(sl->window_specs);
      while (Window_spec *window= windows++)
      {
        for (ORDER *order= window->partition_list->first; order; order= order->next)
          variables.inspect_root(*order->item);
        for (ORDER *order= window->order_list->first; order; order= order->next)
          variables.inspect_root(*order->item);
      }
      for (TABLE_LIST *table= sl->get_table_list(); table; table= table->next_local)
        variables.inspect_root(table->on_expr);
    }
    if (variables.reads.empty())
      return false;
    if (!variables.safe)
      return false;

    auto *ctx= myduck::get_thd_context(thd);
    if (!ctx || !ctx->has_connection())
      return false;

    auto names_equal= [thd](const LEX_CSTRING &a, const LEX_CSTRING &b) {
      if (a.length == b.length && !memcmp(a.str, b.str, a.length))
        return true;
      // The hash's name equality can include a byte-length check (MariaDB 11.4).
      auto *entry= my_hash_search(&thd->user_vars,
                                 reinterpret_cast<const uchar *>(a.str), a.length);
      return entry && entry == my_hash_search(
          &thd->user_vars, reinterpret_cast<const uchar *>(b.str), b.length);
    };
    std::vector<std::pair<LEX_CSTRING, duckdb::Value>> values;
    for (auto *item : variables.reads)
    {
      auto name= item->get_name();
      bool found= false;
      for (const auto &entry : values)
        found|= names_equal(name, entry.first);
      if (found)
        continue;
      duckdb::Value value;
      if (!constant_value(thd, item, value))
        return false;
      values.emplace_back(name, std::move(value));
    }
    statement= myduck::parse_mariadb_statement(
        ctx->get_connection(), query,
        [&](const std::string &name) -> duckdb::Value {
          LEX_CSTRING identifier{ name.data(), name.size() };
          for (const auto &entry : values)
            if (names_equal(identifier, entry.first))
              return entry.second;
          throw duckdb::InvalidInputException("Unrecognized MariaDB user variable");
        });
    return statement->named_param_map.empty();
  }
  catch (...)
  {
    return false;
  }
}

static select_handler *reject_select_pushdown(THD *thd, const char *reason)
{
  try
  {
    if (auto *ctx= myduck::get_thd_context(thd))
      ctx->record_select_pushdown_rejection(thd, reason);
  }
  catch (...)
  {
  }
  return nullptr;
}

/*
  MDEV-43128: under LOCK TABLES (or prelocked mode) the session holds the
  locks on the external table, so the fiber scan's background THD would wait
  for a metadata/table lock the session never releases.  Use the direct
  (RYOW) scan instead,
  reading the external table through the session's own locked handler.
*/
static bool use_direct_cross_engine_scan(THD *thd)
{
  return myduck::get_thd_cross_engine_ryow(thd) ||
         thd->locked_tables_mode != LTM_NONE;
}

using Column_map= std::map<const Field *, Field *>;

static Field *base_column(Field *column, const Column_map &columns)
{
  auto found= columns.find(column);
  return found == columns.end() ? column : found->second;
}

static bool can_run_in_background_scan(Item *item, const TABLE *table,
                                       const Column_map &columns)
{
  if (item->type() == Item::REF_ITEM &&
      item->real_item()->type() != Item::FIELD_ITEM)
    return false;
  item= item->real_item();
  if (item->basic_const_item())
  {
    if (item->result_type() != STRING_RESULT)
      return true;
    StringBuffer<256> buffer;
    const String *text= item->val_str(&buffer);
    return text ? text->well_formed_length() == text->length()
                : item->null_value;
  }
  auto all= [table, &columns](Item **items, uint count) {
    for (uint i= 0; i < count; i++)
      if (!can_run_in_background_scan(items[i], table, columns))
        return false;
    return true;
  };
  switch (item->type())
  {
  case Item::FIELD_ITEM:
    return static_cast<Item_field *>(item)->field &&
           base_column(static_cast<Item_field *>(item)->field, columns)
                   ->table == table;
  case Item::CACHE_ITEM: {
    Item *example= static_cast<Item_cache *>(item)->get_example();
    return example && can_run_in_background_scan(example, table, columns);
  }
  case Item::ROW_ITEM:
    for (uint i= 0; i < item->cols(); i++)
      if (!can_run_in_background_scan(item->element_index(i), table, columns))
        return false;
    return true;
  case Item::COND_ITEM: {
    List_iterator_fast<Item> parts(
        *static_cast<Item_cond *>(item)->argument_list());
    while (Item *part= parts++)
      if (!can_run_in_background_scan(part, table, columns))
        return false;
    return true;
  }
  case Item::FUNC_ITEM: {
    auto *function= static_cast<Item_func *>(item);
    switch (function->functype())
    {
    case Item_func::SUSERVAR_FUNC:
    case Item_func::GUSERVAR_FUNC:
    case Item_func::GSYSVAR_FUNC:
    case Item_func::FUNC_SP:
    case Item_func::UDF_FUNC:
      return false;
    default:
      break;
    }
    Item::vcol_func_processor_result result;
    function->check_vcol_func_processor(&result);
    if ((result.errors & (VCOL_NON_DETERMINISTIC | VCOL_IMPOSSIBLE |
                          VCOL_NEXTVAL | VCOL_AUTO_INC)) ||
        ((result.errors & VCOL_SESSION_FUNC) && function->const_item()))
      return false;
    return all(function->arguments(), function->argument_count());
  }
  default:
    return false;
  }
}

static bool is_null_complemented(const TABLE_LIST *table)
{
  for (; table; table= table->embedding)
    if (table->outer_join)
      return true;
  return false;
}

static void split_conjunction(Item *cond, std::vector<Item *> &parts)
{
  if (!cond)
    return;
  if (cond->type() == Item::COND_ITEM &&
      static_cast<Item_cond *>(cond)->functype() == Item_func::COND_AND_FUNC)
  {
    List_iterator_fast<Item> arguments(
        *static_cast<Item_cond *>(cond)->argument_list());
    while (Item *argument= arguments++)
      split_conjunction(argument, parts);
    return;
  }
  parts.push_back(cond);
}

static bool is_on_table_alone(Item *cond, const TABLE *table)
{
  List<Item_field> fields;
  user_variable_walk(cond, &Item::collect_item_field_processor, &fields);
  List_iterator_fast<Item_field> columns(fields);
  while (Item_field *column= columns++)
    if (!column->field || column->field->table != table)
      return false;
  return !fields.is_empty();
}

using Saved_names= std::vector<std::pair<LEX_CSTRING *, LEX_CSTRING>>;

static void set_name(LEX_CSTRING &name, const LEX_CSTRING &column,
                     Saved_names &saved)
{
  saved.push_back({&name, name});
  name= column;
}

static void name_base_columns(Item *item, const Column_map &columns,
                              Saved_names &saved)
{
  Item *real= item->real_item();
  if (real->type() == Item::FIELD_ITEM)
  {
    auto *column= static_cast<Item_field *>(real);
    const LEX_CSTRING &base=
        base_column(column->field, columns)->field_name;
    while (item->type() == Item::REF_ITEM)
    {
      set_name(item->name, base, saved);
      set_name(static_cast<Item_ident *>(item)->field_name, base, saved);
      item= *static_cast<Item_ref *>(item)->ref;
    }
    set_name(column->name, base, saved);
    set_name(column->field_name, base, saved);
  }
  else if (real->type() == Item::COND_ITEM)
  {
    List_iterator_fast<Item> parts(
        *static_cast<Item_cond *>(real)->argument_list());
    while (Item *part= parts++)
      name_base_columns(part, columns, saved);
  }
  else if (real->type() == Item::FUNC_ITEM)
  {
    auto *function= static_cast<Item_func *>(real);
    for (uint i= 0; i < function->argument_count(); i++)
      name_base_columns(function->arguments()[i], columns, saved);
  }
  else if (real->type() == Item::ROW_ITEM)
    for (uint i= 0; i < real->cols(); i++)
      name_base_columns(real->element_index(i), columns, saved);
}

static void print_with_base_columns(Item *cond, const Column_map &columns,
                                    String &text)
{
  Saved_names saved;
  name_base_columns(cond, columns, saved);
  cond->print(&text, enum_query_type(QT_ITEM_IDENT_DISABLE_DB_TABLE_NAMES |
                                     QT_NO_DATA_EXPANSION));
  for (auto name= saved.rbegin(); name != saved.rend(); ++name)
    *name->first= name->second;
}

struct Printed_condition
{
  std::string text;
  std::vector<Item *> items;
  Column_map columns;
  bool whole= false;
};

static bool print_scan_condition(Item *cond, const TABLE *table,
                                 table_map rejected, bool must_reject_null,
                                 const Column_map &columns,
                                 Printed_condition &printed)
{
  if (!cond->with_subquery() && !(cond->used_tables() & RAND_TABLE_BIT) &&
      can_run_in_background_scan(cond, table, columns) &&
      (!must_reject_null || (cond->not_null_tables() & rejected)))
  {
    StringBuffer<1024> part(&my_charset_utf8mb4_general_ci);
    print_with_base_columns(cond, columns, part);
    printed.text= std::string(part.ptr(), part.length());
    printed.items.push_back(cond);
    printed.whole= true;
    return true;
  }
  if (cond->type() != Item::COND_ITEM ||
      static_cast<Item_cond *>(cond)->functype() != Item_func::COND_OR_FUNC)
    return false;
  Printed_condition any;
  List_iterator_fast<Item> branches(
      *static_cast<Item_cond *>(cond)->argument_list());
  while (Item *branch= branches++)
  {
    std::vector<Item *> parts;
    split_conjunction(branch, parts);
    std::string every;
    for (Item *part : parts)
    {
      Printed_condition one;
      if (print_scan_condition(part, table, rejected, must_reject_null, columns,
                               one))
      {
        every+= (every.empty() ? "(" : " AND (") + one.text + ")";
        any.items.insert(any.items.end(), one.items.begin(), one.items.end());
      }
    }
    if (every.empty())
      return false;
    any.text+= (any.text.empty() ? "(" : " OR (") + every + ")";
  }
  printed= std::move(any);
  return true;
}

static bool is_grouped(Item *item, const SELECT_LEX *select)
{
  List<Item_field> fields;
  if (select->olap != UNSPECIFIED_OLAP_TYPE || item->with_sum_func())
    return false;
  user_variable_walk(item, &Item::collect_item_field_processor, &fields);
  List_iterator_fast<Item_field> used(fields);
  while (Item_field *column= used++)
  {
    bool grouped= false;
    for (ORDER *order= select->group_list.first; order; order= order->next)
    {
      Item *group= (*order->item)->real_item();
      grouped|= group->type() == Item::FIELD_ITEM &&
                static_cast<Item_field *>(group)->field == column->field;
    }
    if (!grouped)
      return false;
  }
  return true;
}

static Column_map columns_below_derived(SELECT_LEX *select, const TABLE *table)
{
  Column_map columns;
  SELECT_LEX_UNIT *unit= select->master_unit();
  TABLE_LIST *derived= unit->derived;
  if (!derived || derived->is_merged_derived() || !derived->table ||
      unit->with_element || unit->first_select()->next_select() ||
      unit->global_parameters()->limit_params.explicit_limit ||
      select->have_window_funcs() || select->olap != UNSPECIFIED_OLAP_TYPE)
    return columns;
  const bool grouped= select->group_list.elements || select->with_sum_func;
  const bool deduplicated= grouped || (select->options & SELECT_DISTINCT);
  List_iterator_fast<Item> items(select->item_list);
  uint position= 0;
  while (Item *item= items++)
  {
    Item *real= item->real_item();
    if (position < derived->table->s->fields &&
        real->type() == Item::FIELD_ITEM)
    {
      Field *column= static_cast<Item_field *>(real)->field;
      const bool collated=
          column && column->cmp_type() == STRING_RESULT &&
          column->type_handler() ==
              Type_handler::get_handler_by_real_type(column->real_type());
      if (column && column->table == table && !(deduplicated && collated) &&
          (!grouped || is_grouped(item, select)))
        columns[derived->table->field[position]]= column;
    }
    position++;
  }
  return columns;
}

static std::vector<Printed_condition>
external_scan_condition(TABLE_LIST *table)
{
  std::vector<Printed_condition> printed;
  SELECT_LEX *select= table->select_lex;
  bool null_complemented= is_null_complemented(table);
  std::vector<Item *> parts;
  Column_map columns;
  table_map rejected= table->table->map;
  auto print= [&](Item *part, bool must_reject_null) {
    Printed_condition condition;
    if (!print_scan_condition(part, table->table, rejected, must_reject_null,
                              columns, condition))
      return;
    condition.columns= columns;
    for (Printed_condition &other : printed)
      if (other.text == condition.text)
      {
        other.items.insert(other.items.end(), condition.items.begin(),
                           condition.items.end());
        other.columns.insert(columns.begin(), columns.end());
        return;
      }
    printed.push_back(std::move(condition));
  };
  while (select)
  {
    parts.clear();
    split_conjunction(select->where, parts);
    for (Item *part : parts)
      print(part, null_complemented);
    TABLE_LIST *derived= select->master_unit()->derived;
    if (!derived || !derived->is_merged_derived())
      break;
    null_complemented|= is_null_complemented(derived);
    select= select->outer_select();
  }
  if (select)
    columns= columns_below_derived(select, table->table);
  if (!columns.empty())
  {
    TABLE_LIST *derived= select->master_unit()->derived;
    rejected= derived->table->map;
    parts.clear();
    split_conjunction(select->outer_select()->where, parts);
    for (Item *part : parts)
      print(part, null_complemented || is_null_complemented(derived));
    columns.clear();
    rejected= table->table->map;
  }
  std::vector<const TABLE_LIST *> seen;
  bool complemented_below= false;
  auto print_on= [&](const TABLE_LIST *join) {
    for (; join; join= join->embedding)
    {
      if (std::find(seen.begin(), seen.end(), join) != seen.end())
        continue;
      seen.push_back(join);
      parts.clear();
      split_conjunction(join->on_expr, parts);
      for (Item *part : parts)
        if (is_on_table_alone(part, table->table) ||
            part->type() == Item::COND_ITEM)
          print(part, complemented_below);
      complemented_below|= join->outer_join && join->on_expr;
    }
  };
  print_on(table);
  for (SELECT_LEX *inner= table->select_lex; inner;
       inner= inner->outer_select())
  {
    TABLE_LIST *derived= inner->master_unit()->derived;
    if (!derived || !derived->is_merged_derived())
      break;
    print_on(derived);
  }
  if (select && select->having)
  {
    parts.clear();
    split_conjunction(select->having, parts);
    for (Item *part : parts)
      if (is_on_table_alone(part, table->table) && !part->with_sum_func() &&
          is_grouped(part, select) && !is_null_complemented(table))
        print(part, false);
  }
  return printed;
}

static std::string
where_of(const std::vector<Printed_condition> &printed)
{
  std::string text;
  for (const Printed_condition &condition : printed)
    text+= (text.empty() ? "(" : " AND (") + condition.text + ")";
  return text;
}

static std::vector<Field *> columns_of(Item *item)
{
  List<Item_field> fields;
  user_variable_walk(item, &Item::collect_item_field_processor, &fields);
  std::vector<Field *> columns;
  List_iterator_fast<Item_field> found(fields);
  while (Item_field *column= found++)
    if (column->field)
      columns.push_back(column->field);
  return columns;
}

static bool is_column_equality(Item *part)
{
  if (part->type() != Item::FUNC_ITEM)
    return false;
  auto *function= static_cast<Item_func *>(part);
  return (function->functype() == Item_func::EQ_FUNC ||
          function->functype() == Item_func::EQUAL_FUNC) &&
         function->arguments()[0]->real_item()->type() == Item::FIELD_ITEM &&
         function->arguments()[1]->real_item()->type() == Item::FIELD_ITEM;
}

static void split_condition(Item *cond, std::vector<Item *> &parts)
{
  std::vector<Item *> conjuncts;
  split_conjunction(cond, conjuncts);
  for (Item *part : conjuncts)
    if (part->type() == Item::COND_ITEM)
    {
      List_iterator_fast<Item> branches(
          *static_cast<Item_cond *>(part)->argument_list());
      while (Item *branch= branches++)
        split_condition(branch, parts);
    }
    else
      parts.push_back(part);
}

static std::vector<std::string>
columns_filtered_by_scan(THD *thd, const TABLE_LIST *table,
                         const std::vector<Printed_condition> &printed,
                         bool through_limit= false)
{
  std::vector<std::string> filtered(table->table->s->fields);
  std::map<Field *, Field *> parent;
  std::vector<Field *> open;
  std::function<Field *(Field *)> root= [&](Field *column) {
    auto found= parent.find(column);
    return found == parent.end() ? column
                                 : (found->second= root(found->second));
  };
  auto join_columns= [&](const std::vector<Field *> &columns) {
    for (size_t i= 1; i < columns.size(); i++)
    {
      Field *left= root(columns[0]), *right= root(columns[i]);
      if (left != right)
        parent[right]= left;
    }
  };
  std::vector<Item *> parts;
  std::vector<const TABLE_LIST *> seen;
  auto add_on= [&](const TABLE_LIST *join) {
    for (; join; join= join->embedding)
      if (std::find(seen.begin(), seen.end(), join) == seen.end())
      {
        seen.push_back(join);
        split_condition(join->on_expr, parts);
      }
  };
  for (const TABLE_LIST *other= first_source_table(thd); other;
       other= other->next_global)
    add_on(other);
  for (SELECT_LEX *select= thd->lex->all_selects_list; select;
       select= select->next_select_in_list())
  {
    SELECT_LEX_UNIT *unit= select->master_unit();
    if (unit->with_element && unit->with_element->is_recursive)
      return filtered;
    split_condition(select->where, parts);
    split_condition(select->having, parts);
    TABLE_LIST *derived= unit->derived;
    add_on(derived);
    const bool unmerged=
        derived && !derived->is_merged_derived() &&
        (through_limit ||
         !unit->global_parameters()->limit_params.explicit_limit);
    if (unmerged && !derived->table)
      return filtered;
    const bool subquery=
        unit->item && unit->item->substype() != Item_subselect::EXISTS_SUBS;
    List_iterator_fast<Item> items(select->item_list);
    uint position= 0;
    while (Item *item= items++)
    {
      std::vector<Field *> columns= columns_of(item);
      if (subquery)
        open.insert(open.end(), columns.begin(), columns.end());
      if (unmerged && position < derived->table->s->fields)
      {
        columns.push_back(derived->table->field[position]);
        join_columns(columns);
      }
      position++;
    }
  }
  std::set<Item *> applied;
  for (const Printed_condition &condition : printed)
    applied.insert(condition.items.begin(), condition.items.end());
  for (Item *part : parts)
  {
    const std::vector<Field *> columns= columns_of(part);
    join_columns(columns);
    if (!is_column_equality(part) && !applied.count(part))
      open.insert(open.end(), columns.begin(), columns.end());
  }
  std::set<Field *> reached;
  for (Field *column : open)
    reached.insert(root(column));
  for (const Printed_condition &condition : printed)
  {
    std::set<uint> columns;
    for (Item *item : condition.items)
      for (Field *column : columns_of(item))
      {
        Field *source= base_column(column, condition.columns);
        if (source->table->s != table->table->s)
          continue;
        Field *applied_to= source->table == table->table
                               ? column
                               : table->table->field[source->field_index];
        if (!reached.count(root(applied_to)))
          columns.insert(source->field_index);
      }
    for (uint column : columns)
      filtered[column]+= "(" + condition.text + ")";
  }
  return filtered;
}

static bool is_read_by_session(THD *thd, const TABLE_LIST *table)
{
  return use_direct_cross_engine_scan(thd) ||
         table->table->s->tmp_table != NO_TMP_TABLE;
}

enum class PlainKind { OTHER, NUMBER, TEXT, BYTES, DATE, CLOCK, BOOL, NUL };

struct PlainItem
{
  PlainKind kind= PlainKind::OTHER;
  bool constant= false;
  CHARSET_INFO *collation= nullptr;
};

static bool plain_same_collation(const PlainItem &a, const PlainItem &b)
{
  return !a.collation || !b.collation || a.collation == b.collation;
}

static bool plain_comparable(const PlainItem &a, const PlainItem &b)
{
  if (a.kind == PlainKind::OTHER || b.kind == PlainKind::OTHER ||
      a.kind == PlainKind::BOOL || b.kind == PlainKind::BOOL ||
      !plain_same_collation(a, b))
    return false;
  if (a.kind == b.kind || a.kind == PlainKind::NUL || b.kind == PlainKind::NUL)
    return true;
  auto reads_text= [](const PlainItem &typed, const PlainItem &text) {
    return (typed.kind == PlainKind::DATE || typed.kind == PlainKind::CLOCK ||
            typed.kind == PlainKind::BYTES) &&
           text.kind == PlainKind::TEXT && text.constant;
  };
  return reads_text(a, b) || reads_text(b, a);
}

static PlainItem plain_common(const PlainItem &a, const PlainItem &b)
{
  if (a.kind == PlainKind::OTHER || b.kind == PlainKind::OTHER ||
      !plain_same_collation(a, b))
    return {};
  if (a.kind == PlainKind::NUL)
    return b;
  if (b.kind != PlainKind::NUL && a.kind != b.kind)
    return {};
  return {a.kind, a.constant && b.constant,
          a.collation ? a.collation : b.collation};
}

static PlainItem plain_leaf(Item *item, bool constant)
{
  switch (item->cmp_type())
  {
  case INT_RESULT:
  case REAL_RESULT:
  case DECIMAL_RESULT:
    return {PlainKind::NUMBER, constant};
  case STRING_RESULT:
    if (item->collation.collation == &my_charset_bin)
      return {PlainKind::BYTES, constant};
    return {PlainKind::TEXT, constant,
            constant ? nullptr : item->collation.collation};
  case TIME_RESULT:
    return {item->field_type() == MYSQL_TYPE_TIME ? PlainKind::CLOCK
                                                  : PlainKind::DATE,
            constant};
  default:
    return {};
  }
}

struct PlainFunction
{
  const char *name;
  const char *args;
  uint min, max;
  PlainKind result;
};

static const PlainFunction plain_functions[]= {
    {"abs", "N", 1, 1, PlainKind::NUMBER},
    {"floor", "N", 1, 1, PlainKind::NUMBER},
    {"ceiling", "N", 1, 1, PlainKind::NUMBER},
    {"round", "NI", 1, 2, PlainKind::NUMBER},
    {"MOD", "NN", 2, 2, PlainKind::NUMBER},
    {"lcase", "T", 1, 1, PlainKind::TEXT},
    {"ucase", "T", 1, 1, PlainKind::TEXT},
    {"trim", "TT", 1, 2, PlainKind::TEXT},
    {"ltrim", "TT", 1, 2, PlainKind::TEXT},
    {"rtrim", "TT", 1, 2, PlainKind::TEXT},
    {"replace", "TTT", 3, 3, PlainKind::TEXT},
    {"left", "TI", 2, 2, PlainKind::TEXT},
    {"right", "TI", 2, 2, PlainKind::TEXT},
    {"concat", "A", 1, 64, PlainKind::TEXT},
    {"octet_length", "T", 1, 1, PlainKind::NUMBER},
    {"char_length", "T", 1, 1, PlainKind::NUMBER},
    {"md5", "T", 1, 1, PlainKind::TEXT},
    {"sha", "T", 1, 1, PlainKind::TEXT},
    {"to_base64", "T", 1, 1, PlainKind::TEXT},
    {"year", "D", 1, 1, PlainKind::NUMBER},
    {"month", "D", 1, 1, PlainKind::NUMBER},
    {"dayofmonth", "D", 1, 1, PlainKind::NUMBER},
    {"hour", "C", 1, 1, PlainKind::NUMBER},
    {"dayname", "D", 1, 1, PlainKind::TEXT},
    {"to_days", "O", 1, 1, PlainKind::NUMBER},
    {"monthname", "D", 1, 1, PlainKind::TEXT},
    {"quarter", "D", 1, 1, PlainKind::NUMBER},
    {"datediff", "DD", 2, 2, PlainKind::NUMBER},
    {"time_to_sec", "C", 1, 1, PlainKind::NUMBER},
    {"unix_timestamp", "D", 1, 1, PlainKind::NUMBER},
    {"week", "DI", 1, 2, PlainKind::NUMBER},
    {"yearweek", "DI", 1, 2, PlainKind::NUMBER},
    {"date_format", "DF", 2, 2, PlainKind::TEXT},
    {"convert_tz", "DFF", 3, 3, PlainKind::DATE},
    {"addtime", "DF", 2, 2, PlainKind::DATE},
    {"subtime", "DF", 2, 2, PlainKind::DATE},
    {"substr", "TII", 2, 3, PlainKind::TEXT},
    {"/", "NN", 2, 2, PlainKind::NUMBER},
    {"cast_as_signed", "N", 1, 1, PlainKind::NUMBER},
};

static bool plain_argument(const PlainItem &arg, Item *item, char wanted)
{
  if (arg.kind == PlainKind::OTHER || arg.kind == PlainKind::BOOL)
    return false;
  switch (wanted)
  {
  case 'N':
    return arg.kind == PlainKind::NUMBER;
  case 'I':
    return arg.kind == PlainKind::NUMBER && arg.constant &&
           item->cmp_type() == INT_RESULT;
  case 'T':
    return arg.kind == PlainKind::TEXT;
  case 'D':
    return arg.kind == PlainKind::DATE;
  case 'F':
    return arg.kind == PlainKind::TEXT && arg.constant;
  case 'O':
    return arg.kind == PlainKind::DATE &&
           (item->field_type() == MYSQL_TYPE_DATE ||
            item->field_type() == MYSQL_TYPE_NEWDATE);
  case 'C':
    return arg.kind == PlainKind::DATE || arg.kind == PlainKind::CLOCK;
  default:
    return arg.kind != PlainKind::BYTES;
  }
}

static PlainItem plain_item(Item *item, const SQL_I_List<ORDER> *grouped);

static PlainItem plain_choice(Item_func *func,
                              const SQL_I_List<ORDER> *grouped, uint from,
                              uint values, uint last)
{
  PlainItem result{PlainKind::NUL, true};
  for (uint i= from; i < from + values; i++)
    result= plain_common(result, plain_item(func->arguments()[i], grouped));
  if (last)
    result= plain_common(result, plain_item(func->arguments()[last], grouped));
  return result;
}

static PlainItem plain_function(Item_func *func,
                                const SQL_I_List<ORDER> *grouped)
{
  const uint count= func->argument_count();
  if (!count || count > 64)
    return {};
  Item **args= func->arguments();
  auto arg= [&](uint i) { return plain_item(args[i], grouped); };
  const auto type= func->functype();
  const PlainItem boolean{PlainKind::BOOL};

  switch (type)
  {
  case Item_func::ISNULL_FUNC:
  case Item_func::ISNOTNULL_FUNC:
    return arg(0).kind == PlainKind::OTHER ? PlainItem{} : boolean;
  case Item_func::NOT_FUNC:
    return arg(0).kind == PlainKind::BOOL ? boolean : PlainItem{};
  case Item_func::EQ_FUNC:
  case Item_func::NE_FUNC:
  case Item_func::LT_FUNC:
  case Item_func::LE_FUNC:
  case Item_func::GE_FUNC:
  case Item_func::GT_FUNC:
  case Item_func::BETWEEN:
  case Item_func::IN_FUNC:
  {
    const PlainItem first= arg(0);
    for (uint i= 1; i < count; i++)
      if (!plain_comparable(first, arg(i)))
        return {};
    return boolean;
  }
  case Item_func::LIKE_FUNC:
  {
    const PlainItem first= arg(0), second= arg(1);
    return first.kind == PlainKind::TEXT && second.kind == PlainKind::TEXT &&
                   plain_same_collation(first, second)
               ? boolean
               : PlainItem{};
  }
  case Item_func::CASE_SEARCHED_FUNC:
  {
    const uint whens= count / 2;
    for (uint i= 0; i < whens; i++)
      if (arg(i).kind != PlainKind::BOOL)
        return {};
    return plain_choice(func, grouped, whens, whens,
                        count % 2 ? count - 1 : 0);
  }
  case Item_func::CASE_SIMPLE_FUNC:
  {
    const uint whens= (count - 1) / 2;
    const PlainItem first= arg(0);
    for (uint i= 1; i <= whens; i++)
      if (!plain_comparable(first, arg(i)))
        return {};
    return plain_choice(func, grouped, whens + 1, whens,
                        (count - 1) % 2 ? count - 1 : 0);
  }
  default:
    break;
  }

  const LEX_CSTRING name= func->func_name_cstring();
  if (!strcmp(name.str, "date_add_interval") && count == 2)
  {
    const PlainItem value= arg(0), amount= arg(1);
    const interval_type unit=
        static_cast<Item_date_add_interval *>(func)->int_type;
    if (value.kind != PlainKind::DATE ||
        !plain_argument(amount, args[1], 'I') ||
        (unit != INTERVAL_YEAR && unit != INTERVAL_QUARTER &&
         unit != INTERVAL_MONTH && unit != INTERVAL_WEEK &&
         unit != INTERVAL_DAY && unit != INTERVAL_HOUR &&
         unit != INTERVAL_MINUTE && unit != INTERVAL_SECOND))
      return {};
    return {PlainKind::DATE};
  }
  if (name.length == 1 && strchr("+-*%", name.str[0]))
  {
    if (name.str[0] == '*' && func->result_type() == DECIMAL_RESULT &&
        args[0]->decimals + args[1]->decimals > 38)
      return {};
    for (uint i= 0; i < count; i++)
      if (arg(i).kind != PlainKind::NUMBER)
        return {};
    return {PlainKind::NUMBER};
  }
  if (!strcmp(name.str, "coalesce") || !strcmp(name.str, "ifnull"))
    return plain_choice(func, grouped, 0, count, 0);
  if (!strcmp(name.str, "nullif"))
    return plain_choice(func, grouped, 0, 2, 0);
  if (!strcmp(name.str, "if") && count == 3)
  {
    const PlainKind condition= arg(0).kind;
    return condition == PlainKind::BOOL || condition == PlainKind::NUMBER
               ? plain_choice(func, grouped, 1, 2, 0)
               : PlainItem{};
  }

  for (const PlainFunction &known : plain_functions)
  {
    if (strcmp(name.str, known.name) || count < known.min || count > known.max)
      continue;
    if ((!strcmp(known.name, "addtime") || !strcmp(known.name, "subtime")) &&
        args[0]->field_type() == MYSQL_TYPE_TIMESTAMP)
      return {};
    PlainItem result{known.result};
    for (uint i= 0; i < count; i++)
    {
      const PlainItem value= arg(i);
      const char wanted= known.args[std::min<size_t>(i, strlen(known.args) - 1)];
      if (!plain_argument(value, args[i], wanted))
        return {};
      if (known.result == PlainKind::TEXT && value.collation)
      {
        if (result.collation && result.collation != value.collation)
          return {};
        result.collation= value.collation;
      }
    }
    return result;
  }
  return {};
}

static PlainItem plain_item(Item *item, const SQL_I_List<ORDER> *grouped)
{
  Item *real= item->real_item();
  switch (real->type())
  {
  case Item::FIELD_ITEM:
  {
    Field *field= static_cast<Item_field *>(real)->field;
    if (!field || field->real_type() == MYSQL_TYPE_ENUM ||
        field->real_type() == MYSQL_TYPE_SET ||
        field->real_type() == MYSQL_TYPE_BIT ||
        field->type_handler() !=
            Type_handler::get_handler_by_real_type(field->real_type()))
      return {};
    if (grouped)
    {
      ORDER *group= grouped->first;
      for (; group; group= group->next)
      {
        Item *by= (*group->item)->real_item();
        if (by->type() == Item::FIELD_ITEM &&
            static_cast<Item_field *>(by)->field == field)
          break;
      }
      if (!group)
        return {};
    }
    return plain_leaf(real, false);
  }
  case Item::NULL_ITEM:
    return {PlainKind::NUL, true};
  case Item::CONST_ITEM:
    return plain_leaf(real, true);
  case Item::COND_ITEM:
  {
    List_iterator<Item> li(*static_cast<Item_cond *>(real)->argument_list());
    while (Item *arg= li++)
      if (plain_item(arg, grouped).kind != PlainKind::BOOL)
        return {};
    return {PlainKind::BOOL, false};
  }
  case Item::SUM_FUNC_ITEM:
  {
    auto *sum= static_cast<Item_sum *>(real);
    const auto type= sum->sum_func();
    const bool adds= type == Item_sum::SUM_FUNC ||
                     type == Item_sum::SUM_DISTINCT_FUNC ||
                     type == Item_sum::AVG_FUNC ||
                     type == Item_sum::AVG_DISTINCT_FUNC;
    if (type == Item_sum::SUM_BIT_FUNC)
      return sum->get_arg(0)->cmp_type() == INT_RESULT &&
                     plain_item(sum->get_arg(0), nullptr).kind ==
                         PlainKind::NUMBER
                 ? PlainItem{PlainKind::NUMBER}
                 : PlainItem{};
    const bool counts= type == Item_sum::COUNT_FUNC ||
                       type == Item_sum::COUNT_DISTINCT_FUNC;
    if (!adds && !counts && type != Item_sum::MIN_FUNC &&
        type != Item_sum::MAX_FUNC)
      return {};
    PlainItem value;
    for (uint i= 0; i < sum->get_arg_count(); i++)
    {
      value= plain_item(sum->get_arg(i), nullptr);
      if (value.kind == PlainKind::OTHER ||
          (adds && value.kind != PlainKind::NUMBER))
        return {};
    }
    if (adds || counts)
      return {PlainKind::NUMBER};
    value.constant= false;
    return value;
  }
  case Item::FUNC_ITEM:
    return plain_function(static_cast<Item_func *>(real), grouped);
  default:
    return {};
  }
}

static bool plain_join_conditions(List<TABLE_LIST> &tables)
{
  List_iterator<TABLE_LIST> li(tables);
  while (TABLE_LIST *tbl= li++)
  {
    if (tbl->on_expr &&
        plain_item(tbl->on_expr, nullptr).kind != PlainKind::BOOL)
      return false;
    if (tbl->nested_join && !plain_join_conditions(tbl->nested_join->join_list))
      return false;
  }
  return true;
}

static bool plain_select(SELECT_LEX *sl)
{
  if (sl->first_inner_unit() || sl->window_funcs.elements ||
      ((sl->options & SELECT_DISTINCT) && sl->order_list.elements))
    return false;
  if (!plain_join_conditions(sl->top_join_list) ||
      (sl->where && plain_item(sl->where, nullptr).kind != PlainKind::BOOL))
    return false;

  const SQL_I_List<ORDER> *grouped=
      sl->group_list.elements || sl->with_sum_func ? &sl->group_list : nullptr;
  for (ORDER *group= sl->group_list.first; group; group= group->next)
    if ((*group->item)->real_item()->type() != Item::FIELD_ITEM ||
        plain_item(*group->item, nullptr).kind == PlainKind::OTHER)
      return false;
  List_iterator<Item> li(sl->item_list);
  while (Item *item= li++)
    if ((grouped || item->real_item()->type() != Item::FIELD_ITEM) &&
        plain_item(item, grouped).kind == PlainKind::OTHER)
      return false;
  for (ORDER *order= sl->order_list.first; order; order= order->next)
    if (plain_item(*order->item, grouped).kind == PlainKind::OTHER)
      return false;
  return !sl->having ||
         plain_item(sl->having, grouped).kind == PlainKind::BOOL;
}

static bool surely_plans(THD *thd, SELECT_LEX *sel_lex,
                         SELECT_LEX_UNIT *sel_unit)
{
  for (TABLE_LIST *tbl= thd->lex->query_tables; tbl; tbl= tbl->next_global)
    if (tbl->derived || tbl->view || tbl->schema_table || !tbl->table)
      return false;
  if (query_mentions(thd, {"adddate", "subdate"}))
    return false;
  if (sel_lex)
    return plain_select(sel_lex);
  if (sel_unit->global_parameters()->order_list.elements)
    return false;
  for (SELECT_LEX *sl= sel_unit->first_select(); sl; sl= sl->next_select())
    if (!plain_select(sl))
      return false;
  return true;
}

static bool in_a_word(char c)
{
  return std::isalnum((unsigned char) c) || c == '_' || c == '.';
}

static void append_shape_of_text(const std::string &text, std::string &shape)
{
  if (text.find('\\') != std::string::npos ||
      text.find('#') != std::string::npos ||
      text.find("/*") != std::string::npos ||
      text.find("--") != std::string::npos)
  {
    shape+= text;
    return;
  }
  std::string last;
  char quote= 0;
  bool in_list= false, between= false;
  for (size_t i= 0; i < text.size();)
  {
    const char c= text[i];
    size_t end= i + 1;
    if (quote)
    {
      if (c == quote)
        quote= 0;
    }
    else if (c == '\'' || c == '"' || c == '`')
    {
      quote= c;
      last= c;
      in_list= false;
    }
    else if (std::isalnum((unsigned char) c) || c == '_')
    {
      while (end < text.size() && in_a_word(text[end]))
        end++;
      size_t digits= i;
      while (digits < end && std::isdigit((unsigned char) text[digits]))
        digits++;
      const bool follows_comparison=
          last == "=" || last == "<" || last == ">" || last == "BETWEEN" ||
          (between && last == "AND") ||
          (in_list && (last == "(" || last == ","));
      if (digits == end && end - i <= 9 && follows_comparison &&
          text[i - 1] != '.')
      {
        shape.append(end - i, '0');
        between= last == "BETWEEN";
        last= "0";
        i= end;
        continue;
      }
      last= text.substr(i, end - i);
      for (char &letter : last)
        letter= std::toupper((unsigned char) letter);
      if (last != "AND" && last != "IN")
        in_list= false;
    }
    else if (!std::isspace((unsigned char) c))
    {
      in_list= (c == '(' && last == "IN") || (c == ',' && in_list);
      last= c;
    }
    shape.append(text, i, end - i);
    i= end;
  }
}

static std::string shape_of_query(THD *thd)
{
  const std::string text(thd->query(), thd->query_length());
  if (text.size() > 4096 || text.find('@') != std::string::npos)
    return std::string();
  std::string shape= std::to_string(thd->variables.collation_connection->number);
  shape+= ' ';
  shape+= std::to_string(thd->variables.sql_mode);
  shape+= ' ';
  shape+= std::to_string(myduck::get_thd_force_no_collation(thd));
  shape+= ' ';
  shape+= thd->db.str ? thd->db.str : "";
  shape+= ' ';
  for (TABLE_LIST *tbl= thd->lex->query_tables; tbl; tbl= tbl->next_global)
  {
    if (tbl->view || tbl->schema_table)
      return std::string();
    if (tbl->derived || !tbl->table)
      continue;
    const LEX_CUSTRING &version= tbl->table->s->tabledef_version;
    if (!version.length)
      return std::string();
    shape.append(reinterpret_cast<const char *>(version.str), version.length);
  }
  append_shape_of_text(text, shape);
  return shape;
}

static std::mutex bound_shapes_mutex;
static std::unordered_set<std::string> bound_shapes;

static bool bound_before(const std::string &shape)
{
  std::lock_guard<std::mutex> guard(bound_shapes_mutex);
  return bound_shapes.count(shape);
}

static void remember_bound(const std::string &shape)
{
  std::lock_guard<std::mutex> guard(bound_shapes_mutex);
  if (bound_shapes.size() >= 4096)
    bound_shapes.clear();
  bound_shapes.insert(shape);
}

static myduck::ResultShape read_result_shape(THD *thd)
{
  myduck::ResultShape shape;
  for (SELECT_LEX *sl= thd->lex->first_select_lex(); sl; sl= sl->next_select())
  {
    shape.selects.emplace_back();
    List_iterator_fast<Item> items(sl->item_list);
    while (Item *item= items++)
    {
      shape.selects.back().emplace_back();
      const auto *column= dynamic_cast<const Item_ident *>(item);
      if (column && column->table_name.str && column->field_name.str)
        shape.selects.back().back()= {
            std::string(column->table_name.str, column->table_name.length),
            std::string(column->field_name.str, column->field_name.length)};
    }
  }
  shape.recursion_steps= thd->variables.max_recursive_iterations;
  return shape;
}

static bool has_session_row_limit(THD *thd)
{
  return thd->lex->sql_command == SQLCOM_SELECT &&
         thd->variables.select_limit != HA_POS_ERROR &&
         !thd->lex->unit.global_parameters()->limit_params.explicit_limit;
}

static bool counts_past_row_limit(THD *thd)
{
  return thd->lex->sql_command == SQLCOM_SELECT &&
         (thd->lex->first_select_lex()->options & OPTION_FOUND_ROWS) &&
         (has_session_row_limit(thd) ||
          thd->lex->unit.global_parameters()->limit_params.explicit_limit);
}

/* Registers them with the thread-local replacement scan registry. */
static void register_external_tables(THD *thd)
{
  myduck::set_external_default_db(
      thd->db.str ? std::string(thd->db.str, thd->db.length) : std::string());
  for (TABLE_LIST *tbl= thd->lex->query_tables; tbl; tbl= tbl->next_global)
    if (!tbl->derived && tbl->table && tbl->table->file->ht != duckdb_hton)
      myduck::register_external_table(tbl->table, std::string(), false, {}, {}, std::string());
}

static bool
duckdb_can_bind(THD *thd, const std::string &query, bool has_external_tables,
                bool bind,
                duckdb::unique_ptr<duckdb::SQLStatement> &statement,
                std::string &error)
{
  std::string shape;
  if (bind)
  {
    shape= shape_of_query(thd);
    bind= shape.empty() || !bound_before(shape);
  }
  has_external_tables&= bind;
  if (has_external_tables)
    register_external_tables(thd);
  const bool result= myduck::duckdb_can_bind(
      thd, query, bind, read_result_shape(thd), statement, error);
  if (has_external_tables)
    myduck::clear_external_tables();
  if (result && bind && !shape.empty())
    remember_bound(shape);
  return result;
}

static bool duckdb_has_table(THD *thd, const TABLE_LIST *table)
{
  auto &thd_context= *myduck::get_thd_context(thd);
  if (!table->is_fqtn && thd->db.str)
    thd_context.config_duckdb_env(std::string(thd->db.str, thd->db.length));
  auto &context= *thd_context.get_connection().context;
  bool found= false;
  context.RunFunctionInTransaction([&]() {
    const duckdb::QualifiedName path(
        duckdb::Identifier::InvalidCatalog(),
        table->is_fqtn ? duckdb::Identifier(
                             std::string(table->db.str, table->db.length))
                       : duckdb::Identifier::InvalidSchema(),
        duckdb::Identifier(
            std::string(table->table_name.str, table->table_name.length)));
    found= duckdb::Catalog::GetEntry(
               context,
               duckdb::EntryLookupInfo(duckdb::CatalogType::TABLE_ENTRY, path),
               duckdb::OnEntryNotFound::RETURN_NULL) != nullptr;
  });
  return found;
}

static bool has_column_by_database(const std::string &query,
                                   const TABLE_LIST *table)
{
  std::string text;
  for (char c : query)
  {
    if (c == '`' || (c == ' ' && !text.empty() && text.back() == '.'))
      continue;
    if (c == '.' && !text.empty() && text.back() == ' ')
      text.pop_back();
    text+= (char) my_tolower(&my_charset_latin1, c);
  }
  std::string name= std::string(table->db.str, table->db.length) + "." +
                    std::string(table->table_name.str, table->table_name.length) +
                    ".";
  for (char &c : name)
    c= (char) my_tolower(&my_charset_latin1, c);
  return text.find(name) != std::string::npos;
}

static const char *external_name_conflict(THD *thd, const std::string &query)
{
  TABLE_LIST *first= first_source_table(thd);
  for (TABLE_LIST *tbl= first; tbl; tbl= tbl->next_global)
  {
    if (!is_source_table(tbl) || tbl->table->file->ht == duckdb_hton)
      continue;
    if (duckdb_has_table(thd, tbl))
      return "DuckDB has another table with the name of an external table";
    for (TABLE_LIST *other= first; other; other= other->next_global)
      if (other != tbl && is_source_table(other) &&
          other->select_lex == tbl->select_lex &&
          !strcasecmp(other->alias.str, tbl->alias.str) &&
          (other->table->file->ht != duckdb_hton ||
           has_column_by_database(query, tbl) ||
           has_column_by_database(query, other)))
        return "two tables have the same name";
  }
  return nullptr;
}

struct External_use
{
  TABLE_LIST *table;
  std::vector<Printed_condition> printed;
  std::string where;
  std::vector<std::string> filtered;
  bool by_session;
  std::string name;
  External_use *copy_of;
  std::vector<Item *> session_conditions;
};

static const SELECT_LEX_UNIT *enclosing_cte_unit(const TABLE_LIST *table)
{
  for (SELECT_LEX *select= table->select_lex; select;
       select= select->outer_select())
    if (select->master_unit()->with_element)
      return select->master_unit();
  return nullptr;
}

static const With_element *enclosing_cte(const TABLE_LIST *table)
{
  const SELECT_LEX_UNIT *unit= enclosing_cte_unit(table);
  return unit ? unit->with_element : nullptr;
}

static bool is_kept_as_cte(THD *thd, const TABLE_LIST *table)
{
  for (SELECT_LEX *select= table->select_lex; select;
       select= select->outer_select())
  {
    const SELECT_LEX_UNIT *unit= select->master_unit();
    if (!unit->with_element)
      continue;
    if (unit->with_element->is_recursive)
      return true;
    for (SELECT_LEX *other= thd->lex->all_selects_list; other;
         other= other->next_select_in_list())
    {
      const SELECT_LEX_UNIT *other_unit= other->master_unit();
      if (other_unit->with_element == unit->with_element &&
          (other_unit != unit || other->first_inner_unit()))
        return true;
    }
  }
  return false;
}

static std::vector<External_use *>
written_uses(const std::vector<External_use *> &uses)
{
  std::vector<External_use *> written;
  for (External_use *use : uses)
  {
    const With_element *cte= enclosing_cte(use->table);
    use->copy_of= nullptr;
    for (External_use *first : written)
      if (cte && enclosing_cte(first->table) == cte &&
          first->where == use->where && first->filtered == use->filtered &&
          !strcmp(first->table->alias.str, use->table->alias.str))
        use->copy_of= first;
    if (!use->copy_of)
      written.push_back(use);
  }
  return written;
}

static void collect_table_refs(duckdb::QueryNode &node,
                               std::vector<duckdb::BaseTableRef *> &refs,
                               std::set<std::string> ctes= {})
{
  using Expression= duckdb::unique_ptr<duckdb::ParsedExpression>;
  for (auto &cte : node.cte_map.map)
  {
    const std::string name=
        duckdb::StringUtil::Lower(cte.first.GetIdentifierName());
    if (cte.second->query_node)
    {
      auto visible= ctes;
      if (cte.second->query_node->type ==
          duckdb::QueryNodeType::RECURSIVE_CTE_NODE)
        visible.insert(name);
      collect_table_refs(*cte.second->query_node, refs, visible);
    }
    ctes.insert(name);
  }

  std::function<void(Expression &)> visit= [&](Expression &expr) {
    if (expr->GetExpressionClass() == duckdb::ExpressionClass::SUBQUERY)
      collect_table_refs(*expr->Cast<duckdb::SubqueryExpression>()
                              .SubqueryMutable()
                              ->node,
                         refs, ctes);
    duckdb::ParsedExpressionIterator::EnumerateChildren(*expr, visit);
  };
  std::function<void(duckdb::TableRef &)> visit_table=
      [&](duckdb::TableRef &ref) {
        if (ref.type == duckdb::TableReferenceType::JOIN)
        {
          auto &join= ref.Cast<duckdb::JoinRef>();
          visit_table(*join.left);
          visit_table(*join.right);
          if (join.condition)
            visit(join.condition);
        }
        else if (ref.type == duckdb::TableReferenceType::SUBQUERY)
          collect_table_refs(*ref.Cast<duckdb::SubqueryRef>().subquery->node,
                             refs, ctes);
        else if (ref.type == duckdb::TableReferenceType::BASE_TABLE)
        {
          auto &table= ref.Cast<duckdb::BaseTableRef>();
          if (!table.GetQualifiedName().Schema().empty() ||
              !ctes.count(duckdb::StringUtil::Lower(
                  table.Table().GetIdentifierName())))
            refs.push_back(&table);
        }
        else
          duckdb::ParsedExpressionIterator::EnumerateTableRefChildren(
              ref, visit, [](duckdb::TableRef &) {});
      };

  if (node.type == duckdb::QueryNodeType::SELECT_NODE)
  {
    auto &select= node.Cast<duckdb::SelectNode>();
    for (Expression &expr : select.select_list)
      visit(expr);
    for (Expression &expr : select.groups.group_expressions)
      visit(expr);
    for (Expression *expr :
         {&select.where_clause, &select.having, &select.qualify})
      if (*expr)
        visit(*expr);
    if (select.from_table)
      visit_table(*select.from_table);
  }
  else if (node.type == duckdb::QueryNodeType::SET_OPERATION_NODE)
  {
    for (auto &child : node.Cast<duckdb::SetOperationNode>().children)
      collect_table_refs(*child, refs, ctes);
  }
  else if (node.type == duckdb::QueryNodeType::RECURSIVE_CTE_NODE)
  {
    auto &recursive= node.Cast<duckdb::RecursiveCTENode>();
    collect_table_refs(*recursive.left, refs, ctes);
    collect_table_refs(*recursive.right, refs, ctes);
  }
  duckdb::ParsedExpressionIterator::EnumerateQueryNodeModifiers(node, visit);
}

static bool name_each_use(const std::string &default_db,
                          const std::string &key,
                          const std::vector<duckdb::BaseTableRef *> &all_refs,
                          std::vector<External_use *> &uses)
{
  for (const External_use *use : uses)
    for (const External_use *other : uses)
      if (enclosing_cte(use->table) &&
          enclosing_cte(use->table) == enclosing_cte(other->table) &&
          enclosing_cte_unit(use->table) != enclosing_cte_unit(other->table))
        return false;

  std::vector<duckdb::BaseTableRef *> refs;
  for (auto *ref : all_refs)
  {
    const auto &schema= ref->GetQualifiedName().Schema().GetIdentifierName();
    if (myduck::external_table_key(schema.empty() ? default_db : schema,
                                   ref->Table().GetIdentifierName()) == key)
      refs.push_back(ref);
  }
  if (refs.size() != uses.size())
    return false;
  std::sort(refs.begin(), refs.end(),
            [](const duckdb::BaseTableRef *a, const duckdb::BaseTableRef *b) {
              return a->query_location.offset < b->query_location.offset;
            });
  for (size_t i= 0; i < refs.size(); i++)
  {
    const auto &alias= refs[i]->alias.empty() ? refs[i]->Table() : refs[i]->alias;
    if (refs[i]->query_location.offset == duckdb::QueryLocation::INVALID_OFFSET ||
        !duckdb::StringUtil::CIEquals(alias.GetIdentifierName(),
                                      uses[i]->table->alias.str))
      return false;
  }
  for (size_t i= 0; i < refs.size(); i++)
  {
    size_t same= 0;
    while (uses[same]->where != uses[i]->where ||
           uses[same]->filtered != uses[i]->filtered)
      same++;
    uses[i]->name= "\x01" + std::to_string(same);
    if (refs[i]->alias.empty())
      refs[i]->alias= refs[i]->Table();
    refs[i]->SetTable(duckdb::Identifier(
        refs[i]->Table().GetIdentifierName() + uses[i]->name));
  }
  return true;
}

static bool is_date_compared_with_time(Item *condition, const Field *column)
{
  if (condition->type() == Item::COND_ITEM)
  {
    List_iterator_fast<Item> parts(
        *static_cast<Item_cond *>(condition)->argument_list());
    while (Item *part= parts++)
      if (is_date_compared_with_time(part, column))
        return true;
    return false;
  }
  if (column->type() != MYSQL_TYPE_DATE ||
      condition->type() != Item::FUNC_ITEM)
    return false;
  auto *function= static_cast<Item_func *>(condition);
  for (uint i= 0; i < function->argument_count(); i++)
  {
    Item *constant= function->arguments()[i];
    if (!constant->const_item() || constant->result_type() != STRING_RESULT ||
        constant->cmp_type() == TIME_RESULT)
      continue;
    StringBuffer<64> buffer;
    const String *text= constant->val_str(&buffer);
    if (text && text->length() > 10 &&
        std::string(text->ptr() + 10, text->length() - 10) != " 00:00:00")
      return true;
  }
  return false;
}

static bool has_temporary_condition_for_mariadb(THD *thd)
{
  if (use_direct_cross_engine_scan(thd))
    return false;
  for (TABLE_LIST *tbl= first_source_table(thd); tbl; tbl= tbl->next_global)
    if (is_source_table(tbl) && tbl->table->file->ht != duckdb_hton &&
        tbl->table->s->tmp_table != NO_TMP_TABLE)
      for (const Printed_condition &condition : external_scan_condition(tbl))
        for (Item *item : condition.items)
          for (Field *read : columns_of(item))
          {
            const Field *column= base_column(read, condition.columns);
            if (column->table == tbl->table &&
                (column->type() == MYSQL_TYPE_YEAR ||
                 column->cmp_type() == TIME_RESULT ||
                 column->type_handler() !=
                     Type_handler::get_handler_by_real_type(
                         column->real_type())))
              return true;
          }
  return false;
}

static bool has_only_full_years(Item *item)
{
  item= item->real_item();
  if (item->basic_const_item())
    return item->type() == Item::NULL_ITEM ||
           (item->result_type() == INT_RESULT &&
            (item->val_int() == 0 ||
             (item->val_int() >= 1901 && item->val_int() <= 2155)));
  if (item->type() == Item::COND_ITEM)
  {
    List_iterator_fast<Item> parts(
        *static_cast<Item_cond *>(item)->argument_list());
    while (Item *part= parts++)
      if (!has_only_full_years(part))
        return false;
  }
  else if (item->type() == Item::FUNC_ITEM)
  {
    auto *function= static_cast<Item_func *>(item);
    for (uint i= 0; i < function->argument_count(); i++)
      if (!has_only_full_years(function->arguments()[i]))
        return false;
  }
  return true;
}

static bool duckdb_reads_differently(Item *condition, const Field *column)
{
  return (column->type() == MYSQL_TYPE_YEAR &&
          !has_only_full_years(condition)) ||
         column->type_handler() !=
             Type_handler::get_handler_by_real_type(column->real_type()) ||
         is_date_compared_with_time(condition, column);
}

static std::vector<Printed_condition>
conditions_of_session_read(const TABLE *table,
                           const std::vector<Printed_condition> &printed)
{
  std::vector<Printed_condition> evaluated;
  for (const Printed_condition &condition : printed)
  {
    if (!condition.whole)
      continue;
    bool own= true, misread= false;
    for (Field *column : columns_of(condition.items[0]))
    {
      own&= column->table == table;
      misread|= duckdb_reads_differently(condition.items[0], column);
    }
    if (own && misread)
      evaluated.push_back(condition);
  }
  return evaluated;
}

static SELECT_LEX *merged_into(SELECT_LEX *select)
{
  for (TABLE_LIST *derived= select->master_unit()->derived;
       derived && derived->is_merged_derived();
       derived= select->master_unit()->derived)
    select= select->outer_select();
  return select;
}

static bool is_rejected_by_where(const TABLE_LIST *table)
{
  if (!table->table || !table->outer_join ||
      is_null_complemented(table->embedding))
    return false;
  std::vector<Item *> parts;
  split_conjunction(table->select_lex->where, parts);
  return std::any_of(parts.begin(), parts.end(), [&](Item *part) {
    return part->not_null_tables() & table->table->map;
  });
}

static bool is_complemented_in_select(const TABLE_LIST *table)
{
  for (;;)
  {
    if (is_null_complemented(table) && !is_rejected_by_where(table))
      return true;
    TABLE_LIST *derived= table->select_lex->master_unit()->derived;
    if (!derived || !derived->is_merged_derived())
      return false;
    table= derived;
  }
}

static void add_column_equality(
    Item *left, Item *right, const Column_map &columns,
    std::vector<std::pair<const Field *, const Field *>> &equal)
{
  left= left->real_item();
  right= right->real_item();
  if (left->type() != Item::FIELD_ITEM || right->type() != Item::FIELD_ITEM)
    return;
  Field *a= static_cast<Item_field *>(left)->field;
  Field *b= static_cast<Item_field *>(right)->field;
  if (a && b)
    equal.push_back({base_column(a, columns), base_column(b, columns)});
}

static std::vector<Item *> conditions_of_select(THD *thd, SELECT_LEX *joined)
{
  std::vector<Item *> parts;
  split_conjunction(joined->where, parts);
  for (TABLE_LIST *tbl= first_source_table(thd); tbl; tbl= tbl->next_global)
  {
    if (merged_into(tbl->select_lex) != joined ||
        is_complemented_in_select(tbl))
      continue;
    for (const TABLE_LIST *join= tbl; join; join= join->embedding)
      split_conjunction(join->on_expr, parts);
    for (SELECT_LEX *select= tbl->select_lex; select != joined;
         select= select->outer_select())
      split_conjunction(select->where, parts);
  }
  return parts;
}

static void add_equalities(
    const std::vector<Item *> &parts, const Column_map &columns,
    bool skip_complemented,
    std::vector<std::pair<const Field *, const Field *>> &equal)
{
  for (Item *part : parts)
  {
    if (!is_column_equality(part) ||
        static_cast<Item_func *>(part)->functype() != Item_func::EQ_FUNC)
      continue;
    Item **arguments= static_cast<Item_func *>(part)->arguments();
    if (skip_complemented)
    {
      bool complemented= false;
      for (uint i= 0; i < 2; i++)
      {
        const Field *column=
            static_cast<Item_field *>(arguments[i]->real_item())->field;
        complemented|=
            column && column->table->pos_in_table_list &&
            is_complemented_in_select(column->table->pos_in_table_list);
      }
      if (complemented)
        continue;
    }
    add_column_equality(arguments[0], arguments[1], columns, equal);
  }
}

static void add_in_equality(
    THD *thd, SELECT_LEX *subquery, SELECT_LEX *outer,
    std::vector<std::pair<const Field *, const Field *>> &equal)
{
  SELECT_LEX_UNIT *unit= subquery->master_unit();
  Item_subselect *item= unit->item;
  if (item->substype() != Item_subselect::IN_SUBS ||
      unit->first_select()->next_select() || subquery->group_list.elements ||
      subquery->with_sum_func || subquery->have_window_funcs() ||
      unit->global_parameters()->limit_params.explicit_limit ||
      subquery->item_list.elements != 1)
    return;
  Item *left= static_cast<Item_in_subselect *>(item)->left_exp();
  Item *column= subquery->item_list.head();
  const bool never_null= !left->maybe_null() && !column->maybe_null();
  auto is_in= [item](Item *part) {
    auto *function= part->type() == Item::FUNC_ITEM
                        ? static_cast<Item_func *>(part)
                        : nullptr;
    return part == item || (function && function->argument_count() == 2 &&
                            function->arguments()[1] == item);
  };
  for (Item *part : conditions_of_select(thd, outer))
  {
    auto *function= part->type() == Item::FUNC_ITEM
                        ? static_cast<Item_func *>(part)
                        : nullptr;
    if (is_in(part) ||
        (never_null && function &&
         function->functype() == Item_func::NOT_FUNC &&
         is_in(function->arguments()[0])))
    {
      add_column_equality(left, column, {}, equal);
      return;
    }
  }
}

struct Binding
{
  std::vector<std::pair<const Field *, const Field *>> equal;
  std::set<const SELECT_LEX *> within;
};

static Binding binding_of_rows(THD *thd, const TABLE_LIST *table)
{
  Binding binding;
  Column_map columns;
  bool complemented= false;
  SELECT_LEX *select= merged_into(table->select_lex);
  const TABLE_LIST *joined= table;
  while (select)
  {
    std::vector<Item *> own;
    for (const TABLE_LIST *part= joined; part;)
    {
      for (const TABLE_LIST *join= part; join; join= join->embedding)
        split_conjunction(join->on_expr, own);
      TABLE_LIST *derived= part->select_lex->master_unit()->derived;
      part= derived && derived->is_merged_derived() ? derived : nullptr;
    }
    add_equalities(own, columns, false, binding.equal);
    complemented|= joined && is_complemented_in_select(joined);
    add_equalities(conditions_of_select(thd, select), columns, complemented,
                   binding.equal);
    binding.within.insert(select);

    SELECT_LEX_UNIT *unit= select->master_unit();
    if (unit->item)
    {
      SELECT_LEX *outer= merged_into(select->outer_select());
      add_in_equality(thd, select, outer, binding.equal);
      select= outer;
      joined= nullptr;
    }
    else if (unit->derived && columns.empty())
    {
      columns= columns_below_derived(select, table->table);
      if (columns.empty())
        break;
      joined= unit->derived;
      select= merged_into(unit->derived->select_lex);
    }
    else
      break;
  }
  return binding;
}

static bool is_integer_column(const Field *column)
{
  return column->cmp_type() == INT_RESULT && column->type() != MYSQL_TYPE_YEAR;
}

static std::map<const Field *, const Field *> equal_columns(
    const std::vector<std::pair<const Field *, const Field *>> &equal)
{
  std::map<const Field *, const Field *> parent;
  std::function<const Field *(const Field *)> root= [&](const Field *column) {
    auto found= parent.find(column);
    return found == parent.end() ? column
                                 : (found->second= root(found->second));
  };
  for (const auto &pair : equal)
  {
    if (!(is_integer_column(pair.first) && is_integer_column(pair.second)) &&
        !(pair.first->table->s == pair.second->table->s &&
          pair.first->field_index == pair.second->field_index))
      continue;
    const Field *left= root(pair.first), *right= root(pair.second);
    if (left != right)
      parent[right]= left;
  }
  std::map<const Field *, const Field *> roots;
  for (const auto &column : parent)
    roots[column.first]= root(column.first);
  for (const auto &column : parent)
    roots[root(column.first)]= root(column.first);
  return roots;
}

static bool same_rows_by_key(const TABLE *table,
                             const std::set<uint> &equal_columns)
{
  for (uint key= 0; key < table->s->keys; key++)
  {
    const KEY &index= table->key_info[key];
    if (!(index.flags & HA_NOSAME) || (index.flags & HA_NULL_PART_KEY))
      continue;
    uint part= 0;
    while (part < index.user_defined_key_parts &&
           !(index.key_part[part].key_part_flag & HA_PART_KEY_SEG) &&
           equal_columns.count(index.key_part[part].fieldnr - 1))
      part++;
    if (part == index.user_defined_key_parts)
      return true;
  }
  return false;
}

struct Scan_conditions
{
  TABLE_LIST *table;
  std::vector<Printed_condition> printed;
};

static std::vector<Scan_conditions> external_scan_conditions(THD *thd)
{
  std::vector<Scan_conditions> scans;
  for (TABLE_LIST *tbl= first_source_table(thd); tbl; tbl= tbl->next_global)
    if (is_source_table(tbl) && tbl->table->file->ht != duckdb_hton)
      scans.push_back({tbl, external_scan_condition(tbl)});

  std::vector<std::vector<Printed_condition>> written;
  for (const Scan_conditions &scan : scans)
    written.push_back(scan.printed);

  for (size_t i= 0; i < scans.size(); i++)
  {
    TABLE *own= scans[i].table->table;
    if (is_read_by_session(thd, scans[i].table) ||
        std::none_of(scans.begin(), scans.end(), [&](const Scan_conditions &s) {
          return s.table != scans[i].table && s.table->table->s == own->s;
        }))
      continue;
    const Binding binding= binding_of_rows(thd, scans[i].table);
    const auto roots= equal_columns(binding.equal);
    for (size_t j= 0; j < scans.size(); j++)
    {
      TABLE *other= scans[j].table->table;
      if (i == j || other->s != own->s || written[j].empty() ||
          is_complemented_in_select(scans[j].table) ||
          is_read_by_session(thd, scans[j].table) ||
          !binding.within.count(merged_into(scans[j].table->select_lex)))
        continue;
      std::set<uint> equal;
      for (uint column= 0; column < own->s->fields; column++)
      {
        auto a= roots.find(own->field[column]);
        auto b= roots.find(other->field[column]);
        if (a != roots.end() && b != roots.end() && a->second == b->second)
          equal.insert(column);
      }
      const bool same_row= same_rows_by_key(own, equal);
      for (const Printed_condition &condition : written[j])
      {
        bool holds= !equal.empty();
        for (Item *item : condition.items)
          for (Field *read : columns_of(item))
          {
            const Field *column= base_column(read, condition.columns);
            holds&= column->table == other &&
                    (same_row || (equal.count(column->field_index) &&
                                  column->cmp_type() != STRING_RESULT));
          }
        if (holds && std::none_of(scans[i].printed.begin(),
                                  scans[i].printed.end(),
                                  [&](const Printed_condition &have) {
                                    return have.text == condition.text;
                                  }))
          scans[i].printed.push_back(condition);
      }
    }
  }
  return scans;
}

static void
register_external_tables(THD *thd, const std::string &query,
                         duckdb::unique_ptr<duckdb::SQLStatement> &statement)
{
  const std::string default_db=
      thd->db.str ? std::string(thd->db.str, thd->db.length) : std::string();
  myduck::set_external_default_db(default_db);
  std::vector<External_use> uses;
  std::map<std::string, std::vector<size_t>> tables;
  const std::vector<Scan_conditions> scans= external_scan_conditions(thd);
  for (const Scan_conditions &scan : scans)
    {
      TABLE_LIST *tbl= scan.table;
      const std::vector<Printed_condition> &printed= scan.printed;
      const std::string where= where_of(printed);
      const bool by_session= is_read_by_session(thd, tbl);
      std::vector<std::string> filtered;
      std::vector<Item *> session_conditions;
      if (!by_session)
        filtered= columns_filtered_by_scan(thd, tbl, printed);
      else
      {
        const std::vector<Printed_condition> evaluated=
            conditions_of_session_read(tbl->table, printed);
        if (!evaluated.empty())
        {
          filtered= columns_filtered_by_scan(thd, tbl, evaluated, true);
          for (const Printed_condition &condition : evaluated)
            session_conditions.push_back(condition.items[0]);
        }
      }
      const TABLE_SHARE *share= tbl->table->s;
      tables[myduck::external_table_key(
                 std::string(share->db.str, share->db.length),
                 std::string(share->table_name.str, share->table_name.length))]
          .push_back(uses.size());
      uses.push_back(
          {tbl, printed, where, std::move(filtered), by_session, {}, nullptr,
           std::move(session_conditions)});
    }


  std::vector<duckdb::BaseTableRef *> refs;
  for (auto &table : tables)
  {
    std::vector<External_use *> same;
    bool any_condition= false, differ= false;
    for (size_t i : table.second)
    {
      same.push_back(&uses[i]);
      any_condition|= !uses[i].by_session && !uses[i].where.empty();
      for (const std::string &column : uses[i].filtered)
        any_condition|= !column.empty();
      differ|= uses[i].where != same[0]->where ||
               uses[i].filtered != same[0]->filtered;
    }
    if (same.size() < 2 || !any_condition || !differ)
      continue;
    if (!statement)
    {
      auto *ctx= myduck::get_thd_context(thd);
      if (!ctx || !ctx->has_connection())
        break;
      try
      {
        statement= myduck::parse_mariadb_statement(ctx->get_connection(), query);
      }
      catch (...)
      {
        break;
      }
    }
    if (refs.empty())
      collect_table_refs(
          *statement->Cast<duckdb::SelectStatement>().node, refs);
    std::vector<External_use *> written= written_uses(same);
    if (name_each_use(default_db, table.first, refs, written))
      for (External_use *use : same)
        if (use->copy_of)
          use->name= use->copy_of->name;
  }

  for (auto &use : uses)
  {
    if (myduck::duckdb_log_options & LOG_DUCKDB_QUERY)
      sql_print_information("CROSS-ENGINE: WHERE for '%s': %s",
                            use.table->table_name.str, use.where.c_str());
    myduck::register_external_table(use.table->table, use.where,
                                    use.by_session, use.filtered,
                                    use.session_conditions, use.name);
  }
}

static bool has_integer_constants(Item *item)
{
  item= item->real_item();
  if (item->basic_const_item())
    return item->result_type() == INT_RESULT || item->type() == Item::NULL_ITEM;
  if (item->type() == Item::COND_ITEM)
  {
    List_iterator_fast<Item> parts(
        *static_cast<Item_cond *>(item)->argument_list());
    while (Item *part= parts++)
      if (!has_integer_constants(part))
        return false;
  }
  else if (item->type() == Item::FUNC_ITEM)
  {
    auto *function= static_cast<Item_func *>(item);
    for (uint i= 0; i < function->argument_count(); i++)
      if (!has_integer_constants(function->arguments()[i]))
        return false;
  }
  return true;
}

static bool compares_integers(Item *condition)
{
  for (const Field *column : columns_of(condition))
    switch (column->real_type())
    {
    case MYSQL_TYPE_TINY:
    case MYSQL_TYPE_SHORT:
    case MYSQL_TYPE_INT24:
    case MYSQL_TYPE_LONG:
    case MYSQL_TYPE_LONGLONG:
      break;
    case MYSQL_TYPE_YEAR:
      if (!has_only_full_years(condition))
        return false;
      break;
    default:
      return false;
    }
  return has_integer_constants(condition);
}

static bool has_cte_copies_for_mariadb(THD *thd)
{
  using Conditions= std::multimap<std::string, Item *>;
  struct Copy
  {
    TABLE_LIST *table;
    Conditions conditions;
    std::string written;
    bool misread;
  };
  std::vector<Copy> seen;
  for (const Scan_conditions &scan : external_scan_conditions(thd))
  {
    TABLE_LIST *tbl= scan.table;
    if (!enclosing_cte(tbl))
      continue;
    const std::string written= where_of(external_scan_condition(tbl));
    bool misread= false;
    Conditions conditions;
    for (const Printed_condition &printed : scan.printed)
      for (Item *item : printed.items)
        for (Field *read : columns_of(item))
          misread|= duckdb_reads_differently(
              item, base_column(read, printed.columns));
    for (const Printed_condition &printed : scan.printed)
      for (Item *item : printed.items)
        conditions.insert({printed.text, item});
    for (const auto &other : seen)
    {
      if (other.table->table->s != tbl->table->s ||
          enclosing_cte(other.table) != enclosing_cte(tbl) ||
          enclosing_cte_unit(other.table) == enclosing_cte_unit(tbl) ||
          strcmp(other.table->alias.str, tbl->alias.str))
        continue;
      if (written != other.written && (misread || other.misread))
        return true;
      for (const Conditions *side :
           {static_cast<const Conditions *>(&conditions),
            static_cast<const Conditions *>(&other.conditions)})
        for (const auto &condition : *side)
          if (conditions.count(condition.first) !=
                  other.conditions.count(condition.first) &&
              !compares_integers(condition.second))
            return true;
    }
    seen.push_back({tbl, std::move(conditions), written, misread});
  }
  return false;
}

static std::unordered_set<const Item *> conditions_left_to_scan(THD *thd)
{
  std::unordered_set<const Item *> left;
  if (thd->lex->sql_command != SQLCOM_SELECT &&
      thd->lex->sql_command != SQLCOM_INSERT_SELECT)
    return left;
  for (const Scan_conditions &scan : external_scan_conditions(thd))
  {
    TABLE_LIST *tbl= scan.table;
    const bool kept_as_cte= is_kept_as_cte(thd, tbl);
    std::vector<Item *> own;
    if (kept_as_cte)
      split_conjunction(tbl->select_lex->where, own);
    const bool by_session= is_read_by_session(thd, tbl);
    const std::vector<Printed_condition> evaluated=
        by_session ? conditions_of_session_read(tbl->table, scan.printed)
                   : scan.printed;
    const std::vector<std::string> filtered=
        columns_filtered_by_scan(thd, tbl, evaluated, by_session);
    for (const Printed_condition &condition : evaluated)
    {
      if (!condition.whole)
        continue;
      for (Item *item : condition.items)
      {
        if (kept_as_cte &&
            std::find(own.begin(), own.end(), item) == own.end())
          continue;
        const std::vector<Field *> columns= columns_of(item);
        if (std::all_of(columns.begin(), columns.end(), [&](Field *column) {
              const Field *base= base_column(column, condition.columns);
              return base->table == tbl->table &&
                     !filtered[base->field_index].empty();
            }))
          left.insert(item);
      }
    }
  }
  return left;
}

select_handler *create_duckdb_select_handler(THD *thd, SELECT_LEX *sel_lex,
                                             SELECT_LEX_UNIT *sel_unit)
{
  /*
    Only handle plain SELECT and INSERT ... SELECT for now.
  */
  if (thd->lex->sql_command != SQLCOM_SELECT &&
      thd->lex->sql_command != SQLCOM_INSERT_SELECT)
    return nullptr;

  try
  {
    if (!sel_lex)
      return reject_select_pushdown(thd, "SELECT query block is unavailable");
    if (sel_lex != thd->lex->first_select_lex() || sel_lex->next_select())
      return reject_select_pushdown(thd, "part of a larger query");
    if (has_duckdb_insert_target(thd))
      return reject_select_pushdown(
          thd, "INSERT ... SELECT target is not eligible for pushdown");
    if (has_unsupported_insert_select_clauses(thd))
      return reject_select_pushdown(
          thd, "INSERT ... SELECT clauses are not supported for pushdown");
    if (query_has_explicit_system_time(thd))
      return reject_select_pushdown(thd, "explicit system-time clause");
    if (query_has_views(thd))
      return reject_select_pushdown(thd, "query references a view");
    if (query_references_invisible_fields(thd))
      return reject_select_pushdown(thd, "query references invisible fields");
    if (query_names_days(thd))
      return reject_select_pushdown(thd, "names of lc_time_names");
    SELECT_LEX *by_position= select_sorted_by_position(thd, sel_lex);
    Duckdb_datetime_texts datetimes;
    if (query_computes_differently(thd, time_zone_has_fixed_offset(thd),
                                   by_position, &datetimes))
      return reject_select_pushdown(thd, "DuckDB would answer differently");

    std::string query;
    if (!extract_source_query(thd, query))
      return reject_select_pushdown(
          thd, "query source is not eligible for pushdown");

    std::vector<std::string> external_tables;
    bool has_duckdb_table= false;

    if (!can_pushdown_to_duckdb(thd, external_tables, has_duckdb_table,
                                !use_direct_cross_engine_scan(thd)))
      return reject_select_pushdown(thd, "tables are not eligible for pushdown");

    /* At least one DuckDB table must participate */
    if (!has_duckdb_table)
      return reject_select_pushdown(thd, "no participating DuckDB table");

    if (!external_tables.empty())
    {
      if (const char *conflict= external_name_conflict(thd, query))
        return reject_select_pushdown(thd, conflict);
      if (has_cte_copies_for_mariadb(thd))
        return reject_select_pushdown(
            thd, "a repeated CTE needs different conditions on one table");
      if (has_temporary_condition_for_mariadb(thd))
        return reject_select_pushdown(
            thd, "a temporary table condition needs MariaDB's comparison");
    }

    /* Do not push down queries with side-effects (e.g. user variables) */
    duckdb::unique_ptr<duckdb::SQLStatement> statement;
    if (!prepare_user_variable_statement(thd, query, statement))
      return reject_select_pushdown(thd, "user variables or side effects");
    const bool surely= surely_plans(thd, sel_lex, nullptr);
    if (!bind_parameters(thd, query, surely, statement))
      return reject_select_pushdown(thd, "parameters of a prepared statement");
    if (by_position &&
        !sort_enums_by_position(thd, query, by_position, statement))
      return reject_select_pushdown(thd, "ORDER BY of an ENUM");
    if (!rewrite_datetime_texts(thd, query, datetimes, statement))
      return reject_select_pushdown(thd, "DuckDB would answer differently");
    std::string error;
    if (!(thd->stmt_arena && thd->stmt_arena->is_stmt_prepare()) &&
        !duckdb_can_bind(thd, query, !external_tables.empty(),
                         !surely, statement,
                         error))
      return reject_select_pushdown(thd, error.c_str());

    auto *handler=
        new ha_duckdb_select_handler(thd, sel_lex, sel_unit, std::move(query));
    handler->set_user_variable_statement(std::move(statement));
    if (!external_tables.empty())
    {
      handler->set_cross_engine(std::move(external_tables));

      if (myduck::duckdb_log_options & LOG_DUCKDB_QUERY)
        sql_print_information("DuckDB: cross-engine pushdown with %zu "
                              "external table(s)",
                              handler->external_table_count());
    }
    return handler;
  }
  catch (...)
  {
    return reject_select_pushdown(thd, "internal error");
  }
}

select_handler *create_duckdb_unit_handler(THD *thd, SELECT_LEX_UNIT *sel_unit)
{
  if (thd->lex->sql_command != SQLCOM_SELECT &&
      thd->lex->sql_command != SQLCOM_INSERT_SELECT)
    return nullptr;

  try
  {
    if (has_duckdb_insert_target(thd))
      return reject_select_pushdown(
          thd, "INSERT ... SELECT target is not eligible for pushdown");
    if (has_unsupported_insert_select_clauses(thd))
      return reject_select_pushdown(
          thd, "INSERT ... SELECT clauses are not supported for pushdown");
    if (query_has_explicit_system_time(thd))
      return reject_select_pushdown(thd, "explicit system-time clause");
    if (query_has_views(thd))
      return reject_select_pushdown(thd, "query references a view");
    if (query_references_invisible_fields(thd))
      return reject_select_pushdown(thd, "query references invisible fields");
    if (query_names_days(thd))
      return reject_select_pushdown(thd, "names of lc_time_names");
    Duckdb_datetime_texts datetimes;
    if (query_computes_differently(thd, time_zone_has_fixed_offset(thd),
                                   nullptr, &datetimes))
      return reject_select_pushdown(thd, "DuckDB would answer differently");

    if (thd->stmt_arena && thd->stmt_arena->is_stmt_prepare())
      return reject_select_pushdown(thd, "query unit is being prepared");

    if (!sel_unit)
      return reject_select_pushdown(thd, "query unit is unavailable");

    std::string query;
    if (!extract_source_query(thd, query))
      return reject_select_pushdown(
          thd, "query source is not eligible for pushdown");

    std::vector<std::string> external_tables;
    bool has_duckdb_table= false;

    if (!can_pushdown_to_duckdb(thd, external_tables, has_duckdb_table,
                                !use_direct_cross_engine_scan(thd)))
      return reject_select_pushdown(thd, "tables are not eligible for pushdown");

    if (!has_duckdb_table)
      return reject_select_pushdown(thd, "no participating DuckDB table");

    if (!external_tables.empty())
    {
      if (const char *conflict= external_name_conflict(thd, query))
        return reject_select_pushdown(thd, conflict);
      if (has_cte_copies_for_mariadb(thd))
        return reject_select_pushdown(
            thd, "a repeated CTE needs different conditions on one table");
      if (has_temporary_condition_for_mariadb(thd))
        return reject_select_pushdown(
            thd, "a temporary table condition needs MariaDB's comparison");
    }

    duckdb::unique_ptr<duckdb::SQLStatement> statement;
    if (!prepare_user_variable_statement(thd, query, statement))
      return reject_select_pushdown(thd, "user variables or side effects");
    const bool surely= surely_plans(thd, nullptr, sel_unit);
    if (!bind_parameters(thd, query, surely, statement))
      return reject_select_pushdown(thd, "parameters of a prepared statement");
    if (!rewrite_datetime_texts(thd, query, datetimes, statement))
      return reject_select_pushdown(thd, "DuckDB would answer differently");
    std::string error;
    if (!duckdb_can_bind(thd, query, !external_tables.empty(),
                         !surely, statement,
                         error))
      return reject_select_pushdown(thd, error.c_str());

    auto *handler=
        new ha_duckdb_select_handler(thd, sel_unit, std::move(query));
    handler->set_user_variable_statement(std::move(statement));
    if (!external_tables.empty())
    {
      handler->set_cross_engine(std::move(external_tables));

      if (myduck::duckdb_log_options & LOG_DUCKDB_QUERY)
        sql_print_information("DuckDB: cross-engine UNION pushdown with %zu "
                              "external table(s)",
                              handler->external_table_count());
    }
    return handler;
  }
  catch (...)
  {
    return reject_select_pushdown(thd, "internal error");
  }
}

/* ----- ha_duckdb_select_handler implementation ----- */

ha_duckdb_select_handler::ha_duckdb_select_handler(THD *thd_arg,
                                                   SELECT_LEX *sel_lex,
                                                   SELECT_LEX_UNIT *sel_unit,
                                                   std::string &&query)
    : select_handler(thd_arg, duckdb_hton, sel_lex, sel_unit),
      current_row_index(0), query_string(thd_arg->charset())
{
  query_string.length(0);
  query_string.append(query.c_str(), query.length());
}

ha_duckdb_select_handler::ha_duckdb_select_handler(THD *thd_arg,
                                                   SELECT_LEX_UNIT *sel_unit,
                                                   std::string &&query)
    : select_handler(thd_arg, duckdb_hton, sel_unit), current_row_index(0),
      query_string(thd_arg->charset())
{
  query_string.length(0);
  query_string.append(query.c_str(), query.length());
}

/* select_handler::execute() skips end_scan() on some error paths. */
ha_duckdb_select_handler::~ha_duckdb_select_handler()
{
  if (has_cross_engine)
    myduck::clear_external_tables();
  end_interruptible();
}

void ha_duckdb_select_handler::end_interruptible()
{
  if (interruptible_ctx)
  {
    interruptible_ctx->end_interruptible();
    interruptible_ctx= nullptr;
  }
}

/* The values in a text as "id: 1, name: a", joined as MariaDB does: 1-a */
static std::string values_of_key(const std::string &key)
{
  std::string values;
  size_t begin= 0;
  while (true)
  {
    const size_t value= key.find(": ", begin);
    if (value == std::string::npos)
      return key;
    const size_t end= key.find(", ", value);
    values+= key.substr(value + 2, end - value - 2);
    if (end == std::string::npos)
      return values;
    values+= "-";
    begin= end + 2;
  }
}

/* The message of DuckDB without what the engine puts before it */
static std::string error_of_duckdb(const std::string &error)
{
  static const std::string flush= "DeltaAppender flush failed: ";
  std::string text= error.substr(0, error.find('\n'));
  if (duckdb::StringUtil::StartsWith(text, flush))
    text.erase(0, flush.size());
  return text;
}

/* A value of the user can be in the text, but not before the first quote */
static std::string phrase_of_error(const std::string &text)
{
  const size_t quote= text.find('"');
  return text.substr(0, quote == std::string::npos ? quote : quote + 1);
}

static bool is_constraint_error(const std::string &text)
{
  return duckdb::StringUtil::StartsWith(text, "Constraint Error: ") ||
         duckdb::StringUtil::StartsWith(text, "TransactionContext Error: ");
}

static bool is_duplicate_key_error(const std::string &error)
{
  const std::string text= error_of_duckdb(error);
  return is_constraint_error(text) &&
         duckdb::StringUtil::EndsWith(phrase_of_error(text),
                                      "uplicate key \"");
}

void report_duckdb_error(THD *thd, const std::string &error, int number,
                         const char *from)
{
  using duckdb::StringUtil;
  const std::string text= error_of_duckdb(error);
  const std::string type= text.substr(0, text.find(':'));
  const std::string phrase= phrase_of_error(text);
  const bool is_conflict= type == "TransactionContext Error";
  if (thd->killed)
    thd->send_kill_message();
  else if (is_duplicate_key_error(error))
  {
    const std::string values= values_of_key(
        text.substr(phrase.size(), text.rfind('"') - phrase.size()));
    my_printf_error(ER_DUP_ENTRY, ER_THD(thd, ER_DUP_ENTRY_WITH_KEY_NAME),
                    MYF(0), values.c_str(), "PRIMARY");
  }
  else if (is_conflict && StringUtil::Contains(phrase, "onflict") &&
           !thd->is_error())
  {
    /* DuckDB has ended the transaction, as InnoDB does after a deadlock */
    thd->mark_transaction_to_rollback(true);
    my_printf_error(ER_LOCK_DEADLOCK, "%s; try restarting transaction", MYF(0),
                    text.c_str());
  }
  else
    my_error(ER_GET_ERRMSG, MYF(0), number, error.c_str(), from);
}

void report_batch_error(THD *thd, const std::string &error, int number,
                        const char *from)
{
  if (!thd->killed && is_duplicate_key_error(error) &&
      (thd->in_sub_stmt ||
       thd_test_options(thd, OPTION_NOT_AUTOCOMMIT | OPTION_BEGIN)))
    my_error(ER_GET_ERRMSG, MYF(0), number, error.c_str(), from);
  else
    report_duckdb_error(thd, error, number, from);
}

void ha_duckdb_select_handler::set_user_variable_statement(
    duckdb::unique_ptr<duckdb::SQLStatement> statement)
{
  user_variable_statement= std::move(statement);
}

void ha_duckdb_select_handler::set_cross_engine(
    std::vector<std::string> &&tables)
{
  has_cross_engine= true;
  external_table_names= std::move(tables);
}

size_t ha_duckdb_select_handler::external_table_count() const
{
  return external_table_names.size();
}

int ha_duckdb_select_handler::init_scan()
{
  DBUG_ENTER("ha_duckdb_select_handler::init_scan");

  auto *ctx= myduck::get_thd_context(thd);
  std::string flush_error;
  if (ctx->has_buffered_rows() &&
      ctx->reads_buffered_rows(thd->lex->query_tables) &&
      ctx->flush_appenders(flush_error))
  {
    report_batch_error(thd, flush_error);
    DBUG_RETURN(HA_ERR_INTERNAL_ERROR);
  }

  const std::string sql(query_string.ptr(), query_string.length());

  /* Register external tables with the thread-local replacement scan registry
   */
  if (has_cross_engine)
  {
    try
    {
      register_external_tables(thd, sql, user_variable_statement);
    }
    catch (const std::exception &e)
    {
      myduck::clear_external_tables();
      report_duckdb_error(thd, e.what());
      DBUG_RETURN(HA_ERR_INTERNAL_ERROR);
    }
  }

  interruptible_ctx= myduck::get_thd_context(thd);
  if (interruptible_ctx->has_connection())
    myduck::take_recursion_limit_reached(
        *interruptible_ctx->get_connection().context);
  returned_rows= 0;
  counted_rows= HA_POS_ERROR;

  std::string error;
  if (!counts_past_row_limit(thd) || count_found_rows(sql, error))
    query_stream= myduck::duckdb_stream_mariadb_query(
        thd, sql, error, true, std::move(user_variable_statement));

  if (!query_stream)
  {
    if (has_cross_engine)
      myduck::clear_external_tables();
    end_interruptible();
    report_duckdb_error(thd, error);
    DBUG_RETURN(HA_ERR_INTERNAL_ERROR);
  }

  current_chunk.reset();
  current_row_index= 0;

  DBUG_RETURN(0);
}

bool ha_duckdb_select_handler::count_found_rows(const std::string &sql,
                                                std::string &error)
{
  try
  {
    if (!user_variable_statement)
      user_variable_statement= myduck::parse_mariadb_statement(
          interruptible_ctx->get_connection(), sql);
    auto stream= myduck::duckdb_stream_mariadb_query(
        thd, sql, error, true,
        myduck::count_rows_statement(*user_variable_statement));
    if (!stream)
      return false;
    auto chunk= stream->Fetch();
    if (chunk && chunk->size())
      counted_rows= chunk->GetValue(0, 0).GetValue<int64_t>();
    else
      error= stream->HasError() ? stream->GetError() : "no row count";
    stream.reset();
    myduck::get_thd_context(thd)->end_interruptible();
    return counted_rows != HA_POS_ERROR;
  }
  catch (std::exception &e)
  {
    error= duckdb::ErrorData(e).Message();
  }
  catch (...)
  {
    error= "unknown exception";
  }
  return false;
}

int ha_duckdb_select_handler::next_row()
{
  DBUG_ENTER("ha_duckdb_select_handler::next_row");

  if (!query_stream)
    DBUG_RETURN(HA_ERR_INTERNAL_ERROR);

  if (has_session_row_limit(thd) && returned_rows >= thd->variables.select_limit)
    DBUG_RETURN(HA_ERR_END_OF_FILE);

  /* Fetch a new chunk when the current one is exhausted */
  if (!current_chunk || current_row_index >= current_chunk->size())
  {
    /*
      QueryResultStream::Fetch() runs query tasks on this thread until a
      chunk is buffered. It returns null at the end of the stream and on
      an execution error (recorded on the stream), and throws once the
      stream has failed.
    */
    try
    {
      do
        current_chunk= query_stream->Fetch();
      while (current_chunk && current_chunk->size() == 0);
    }
    catch (std::exception &e)
    {
      current_chunk.reset();
      if (!query_stream->HasError())
        query_stream->SetError(duckdb::ErrorData(e));
    }
    catch (...)
    {
      current_chunk.reset();
      if (!query_stream->HasError())
        query_stream->SetError(duckdb::ErrorData("unknown exception"));
    }

    if (!current_chunk)
    {
      if (query_stream->HasError())
      {
        report_duckdb_error(thd, query_stream->GetError());
        DBUG_RETURN(HA_ERR_INTERNAL_ERROR);
      }
      DBUG_RETURN(HA_ERR_END_OF_FILE);
    }

    current_row_index= 0;
  }

  /*
    Store the fields into table->record[0].
    The select_handler framework provides `table` which is a temporary
    table with one Field per item in the select list.
  */
  size_t col_count= current_chunk->ColumnCount();
  size_t field_count= 0;

  for (Field **f= table->field; *f; f++)
    field_count++;

  if (col_count != field_count)
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_INTERNAL_ERROR,
             "DuckDB result column count does not match MariaDB metadata",
             "DuckDB");
    DBUG_RETURN(HA_ERR_INTERNAL_ERROR);
  }

  try
  {
    for (size_t col_idx= 0; col_idx < col_count; col_idx++)
    {
      duckdb::Value value= current_chunk->GetValue(col_idx, current_row_index);
      Field *field= table->field[col_idx];
      store_duckdb_field_in_mysql_format(field, value, thd);
    }
  }
  catch (std::exception &e)
  {
    report_duckdb_error(thd, duckdb::ErrorData(e).Message());
    DBUG_RETURN(HA_ERR_INTERNAL_ERROR);
  }
  catch (...)
  {
    report_duckdb_error(thd, "unknown exception");
    DBUG_RETURN(HA_ERR_INTERNAL_ERROR);
  }

  current_row_index++;
  returned_rows++;
  DBUG_RETURN(0);
}

int ha_duckdb_select_handler::end_scan()
{
  DBUG_ENTER("ha_duckdb_select_handler::end_scan");

  if (has_cross_engine)
    myduck::clear_external_tables();

  current_chunk.reset();
  query_stream.reset();
  auto *ctx= myduck::get_thd_context(thd);
  if (ctx->has_connection() &&
      myduck::take_recursion_limit_reached(*ctx->get_connection().context))
    push_warning_printf(
        thd, Sql_condition::WARN_LEVEL_WARN, ER_QUERY_RESULT_INCOMPLETE,
        ER_THD(thd, ER_QUERY_RESULT_INCOMPLETE), "max_recursive_iterations =",
        (ulonglong) thd->variables.max_recursive_iterations);
  const auto &limit= thd->lex->unit.global_parameters()->limit_params;
  if (counted_rows != HA_POS_ERROR)
    thd->limit_found_rows= counted_rows;
  else if (thd->lex->sql_command == SQLCOM_SELECT &&
      (!limit.explicit_limit ||
       (!thd->lex->unit.is_unit_op() && (returned_rows || !limit.offset_limit))))
  {
    Item *offset= limit.offset_limit;
    thd->limit_found_rows=
        returned_rows + (offset ? (ha_rows) offset->val_uint() : 0);
  }
  current_row_index= 0;
  end_interruptible();

  free_tmp_table(thd, table);
  table= 0;

  DBUG_RETURN(0);
}
