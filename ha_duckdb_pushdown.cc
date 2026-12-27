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
#include "log.h"

#undef UNKNOWN

#include "ha_duckdb.h"
#include "ha_duckdb_pushdown.h"
#include "duckdb_select.h"
#include "duckdb_query.h"
#include "duckdb_context.h"
#include "cross_engine_scan.h"
#include "duckdb_config.h"
#include "duckdb_timezone.h"
#include "duckdb_log.h"
#include "duckdb_mariadb_json.h"
#include "mariadb_dialect.h"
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

#include <cmath>
#include <mutex>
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
      if (computes_differently(argument, fixed_offset, in_text))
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
      if (computes_differently(sum->get_arg(i), fixed_offset, in_text))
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

static bool joins_differently(List<TABLE_LIST> &tables,
                                    bool fixed_offset)
{
  List_iterator<TABLE_LIST> li(tables);
  while (TABLE_LIST *tbl= li++)
    if (computes_differently(tbl->on_expr, fixed_offset) ||
        (tbl->nested_join &&
         joins_differently(tbl->nested_join->join_list, fixed_offset)))
      return true;
  return false;
}

static bool query_computes_differently(THD *thd, bool fixed_offset)
{
  for (SELECT_LEX *sl= thd->lex->all_selects_list; sl;
       sl= sl->next_select_in_list())
  {
    if (unites_time_with_text(sl))
      return true;
    List_iterator_fast<Item> items(sl->item_list);
    while (Item *item= items++)
      if (computes_differently(item, fixed_offset))
        return true;
    if (computes_differently(sl->where, fixed_offset) ||
        computes_differently(sl->having, fixed_offset) ||
        computes_differently(&sl->group_list, fixed_offset) ||
        computes_differently(&sl->order_list, fixed_offset) ||
        joins_differently(sl->top_join_list, fixed_offset))
      return true;
    List_iterator_fast<Window_spec> windows(sl->window_specs);
    while (Window_spec *window= windows++)
      if (computes_differently(window->partition_list, fixed_offset) ||
          computes_differently(window->order_list, fixed_offset))
        return true;
  }
  return false;
}

bool duckdb_dml_differs_from_mariadb(THD *thd)
{
  const bool fixed_offset= time_zone_has_fixed_offset(thd);
  if (query_names_days(thd) || query_extracts_week(thd) ||
      query_computes_differently(thd, fixed_offset))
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

static bool user_variable_value(THD *thd, Item_func_get_user_var *item,
                                 duckdb::Value &value)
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
      if (!user_variable_value(thd, item, value))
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

/*
  MDEV-43098: remove subquery-bearing predicates from a per-table condition
  before printing it into the external scan's synthetic SELECT.  An
  uncorrelated subquery has used_tables() == 0, so make_cond_for_table()
  retains it; executing it inside the fiber's SELECT can read a DuckDB table,
  push the synthetic SELECT down to DuckDB again, and recurse without bound.
*/
static COND *prune_subqueries_from_cond(THD *thd, COND *cond)
{
  if (!cond || !cond->with_subquery())
    return cond;

  if (cond->type() == Item::COND_ITEM)
  {
    Item_cond *icond= static_cast<Item_cond *>(cond);
    if (icond->functype() == Item_func::COND_AND_FUNC)
    {
      Item_cond_and *new_cond= new (thd->mem_root) Item_cond_and(thd);
      if (!new_cond)
        return nullptr;
      List_iterator<Item> li(*icond->argument_list());
      Item *item;
      while ((item= li++))
      {
        Item *fix= prune_subqueries_from_cond(thd, item);
        if (fix)
          new_cond->argument_list()->push_back(fix, thd->mem_root);
      }
      switch (new_cond->argument_list()->elements)
      {
      case 0:
        return nullptr;
      case 1:
        return new_cond->argument_list()->head();
      default:
        if (new_cond->fix_fields(thd, nullptr))
          return nullptr;
        return new_cond;
      }
    }
    if (icond->functype() == Item_func::COND_OR_FUNC)
    {
      Item_cond_or *new_cond= new (thd->mem_root) Item_cond_or(thd);
      if (!new_cond)
        return nullptr;
      List_iterator<Item> li(*icond->argument_list());
      Item *item;
      while ((item= li++))
      {
        Item *fix= prune_subqueries_from_cond(thd, item);
        if (!fix)
          return nullptr;
        new_cond->argument_list()->push_back(fix, thd->mem_root);
      }
      if (new_cond->fix_fields(thd, nullptr))
        return nullptr;
      return new_cond;
    }
  }
  return nullptr;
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

static void register_external_tables(THD *thd)
{
  myduck::set_external_default_db(
      thd->db.str ? std::string(thd->db.str, thd->db.length) : std::string());
  for (TABLE_LIST *tbl= thd->lex->query_tables; tbl; tbl= tbl->next_global)
    if (!tbl->derived && tbl->table && tbl->table->file->ht != duckdb_hton)
      myduck::register_external_table(tbl->table, std::string(), false, false);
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
  const bool result=
      myduck::duckdb_can_bind(thd, query, bind, statement, error);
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

static void register_external_tables(THD *thd, SELECT_LEX *select_lex,
                                     SELECT_LEX_UNIT *lex_unit)
{
  const std::string default_db=
      thd->db.str ? std::string(thd->db.str, thd->db.length) : std::string();
  myduck::set_external_default_db(default_db);
  std::map<TABLE_SHARE *, std::pair<std::string, bool>> conditions;
  auto print_conditions= [&](SELECT_LEX *sl) {
    for (TABLE_LIST *tbl= sl->get_table_list(); tbl; tbl= tbl->next_global)
    {
      if (tbl->derived || !tbl->table ||
          tbl->table->file->ht == duckdb_hton || !sl->where)
        continue;
      COND *table_cond=
          make_cond_for_table(thd, sl->where, tbl->table->map,
                              tbl->table->map, -1, false, false);
      auto &condition= conditions[tbl->table->s];
      if (table_cond && table_cond->with_subquery())
      {
        condition.second= true;
        table_cond= prune_subqueries_from_cond(thd, table_cond);
      }
      if (table_cond)
      {
        StringBuffer<1024> buf;
        table_cond->print(&buf, QT_ITEM_IDENT_DISABLE_DB_TABLE_NAMES);
        if (myduck::duckdb_log_options & LOG_DUCKDB_QUERY)
          sql_print_information("CROSS-ENGINE: WHERE for '%s': %.*s",
                                tbl->table_name.str, (int) buf.length(),
                                buf.ptr());
        condition.first= std::string(buf.ptr(), buf.length());
      }
    }
  };
  if (select_lex)
    print_conditions(select_lex);
  else if (lex_unit)
    for (SELECT_LEX *sl= lex_unit->first_select(); sl; sl= sl->next_select())
      print_conditions(sl);
  for (TABLE_LIST *tbl= first_source_table(thd); tbl; tbl= tbl->next_global)
    if (is_source_table(tbl) && tbl->table->file->ht != duckdb_hton)
    {
      const auto &condition= conditions[tbl->table->s];
      myduck::register_external_table(tbl->table, condition.first,
                                      use_direct_cross_engine_scan(thd),
                                      condition.second);
    }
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
    if (query_computes_differently(thd,
                                         time_zone_has_fixed_offset(thd)))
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
    }

    /* Do not push down queries with side-effects (e.g. user variables) */
    duckdb::unique_ptr<duckdb::SQLStatement> statement;
    if (!prepare_user_variable_statement(thd, query, statement))
      return reject_select_pushdown(thd, "user variables or side effects");
    std::string error;
    if (!(thd->stmt_arena && thd->stmt_arena->is_stmt_prepare()) &&
        !duckdb_can_bind(thd, query, !external_tables.empty(),
                         !surely_plans(thd, sel_lex, nullptr), statement,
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
    if (query_computes_differently(thd,
                                         time_zone_has_fixed_offset(thd)))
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
    }

    duckdb::unique_ptr<duckdb::SQLStatement> statement;
    if (!prepare_user_variable_statement(thd, query, statement))
      return reject_select_pushdown(thd, "user variables or side effects");
    std::string error;
    if (!duckdb_can_bind(thd, query, !external_tables.empty(),
                         !surely_plans(thd, nullptr, sel_unit), statement,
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
      register_external_tables(thd, select_lex, lex_unit);
    }
    catch (const std::exception &e)
    {
      myduck::clear_external_tables();
      report_duckdb_error(thd, e.what());
      DBUG_RETURN(HA_ERR_INTERNAL_ERROR);
    }
  }

  interruptible_ctx= myduck::get_thd_context(thd);

  std::string error;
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

int ha_duckdb_select_handler::next_row()
{
  DBUG_ENTER("ha_duckdb_select_handler::next_row");

  if (!query_stream)
    DBUG_RETURN(HA_ERR_INTERNAL_ERROR);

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
  DBUG_RETURN(0);
}

int ha_duckdb_select_handler::end_scan()
{
  DBUG_ENTER("ha_duckdb_select_handler::end_scan");

  if (has_cross_engine)
    myduck::clear_external_tables();

  current_chunk.reset();
  query_stream.reset();
  current_row_index= 0;
  end_interruptible();

  free_tmp_table(thd, table);
  table= 0;

  DBUG_RETURN(0);
}
