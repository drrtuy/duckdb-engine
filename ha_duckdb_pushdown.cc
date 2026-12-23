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

#include "ha_duckdb_pushdown.h"
#include "duckdb_select.h"
#include "duckdb_query.h"
#include "duckdb_context.h"
#include "cross_engine_scan.h"
#include "ddl_convertor.h"
#include "duckdb_config.h"
#include "duckdb_log.h"
#include "mariadb_dialect.h"
#include "item_func.h"
#include "item_cmpfunc.h"
#include "item_sum.h"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/storage/statistics/numeric_stats.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parser/sql_statement.hpp"

#include <cmath>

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

  const bool &found() const { return m_found; }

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

template <typename VISITOR>
static bool any_join_condition(SELECT_LEX *sl, VISITOR visit)
{
  for (TABLE_LIST *leaf= sl->get_table_list(); leaf; leaf= leaf->next_local)
    for (TABLE_LIST *tbl= leaf; tbl; tbl= tbl->embedding)
      if (tbl->on_expr && visit(tbl->on_expr))
        return true;
  return false;
}

template <typename VISITOR>
static bool any_window_key(SELECT_LEX *sl, VISITOR visit)
{
  List_iterator_fast<Window_spec> windows(sl->window_specs);
  while (Window_spec *window= windows++)
    for (auto *keys : {window->partition_list, window->order_list})
      for (ORDER *order= keys->first; order; order= order->next)
        if (visit(*order->item))
          return true;
  return false;
}

static bool query_references_invisible_fields(THD *thd)
{
  Invisible_field_enumerator enumerator(thd);
  auto inspect= [&](Item *item) {
    if (item && !enumerator.found())
      walk_field_refs(item, &enumerator);
    return enumerator.found();
  };

       sl= sl->next_select_in_list())
  for (SELECT_LEX *sl : resolved_selects(thd))
  {
    List_iterator_fast<Item> items(sl->item_list);
    while (Item *item= items++)
      inspect(item);
    inspect(sl->where);
    inspect(sl->having);
    for (ORDER *order= sl->group_list.first; order; order= order->next)
      inspect(*order->item);
    for (ORDER *order= sl->order_list.first; order; order= order->next)
      inspect(*order->item);
    if (any_window_key(sl, inspect) || any_join_condition(sl, inspect) ||
        enumerator.found())
      return true;
  }
  return false;
}

class Inet_field_enumerator : public Field_enumerator
{
public:
  void visit_field(Item_field *item) override
  {
    if (item->field && is_inet_field(item->field))
      m_found= true;
  }

  const bool &found() const { return m_found; }

private:
  bool m_found= false;
};

static bool is_inet_column(Item *item)
{
  Item *real= item->real_item();
  return real->type() == Item::FIELD_ITEM &&
         is_inet_type(real->type_handler());
}

static bool computes_with_inet(Item *item)
{
  if (!item)
    return false;
  item= item->real_item();
  if (is_inet_type(item->type_handler()))
    return true;

  switch (item->type())
  {
  case Item::COND_ITEM: {
    List_iterator_fast<Item> arguments(
        *static_cast<Item_cond *>(item)->argument_list());
    while (Item *argument= arguments++)
      if (computes_with_inet(argument))
        return true;
    return false;
  }
  case Item::FUNC_ITEM: {
    auto *function= static_cast<Item_func *>(item);
    Item **arguments= function->arguments();
    const uint count= function->argument_count();
    const auto type= function->functype();
    if ((type == Item_func::ISNULL_FUNC || type == Item_func::ISNOTNULL_FUNC) &&
        count == 1 && is_inet_column(arguments[0]))
      return false;
    if (type == Item_func::EQ_FUNC && count == 2 &&
        is_inet_column(arguments[0]) && is_inet_column(arguments[1]) &&
        arguments[0]->type_handler() == arguments[1]->type_handler())
      return false;
    for (uint i= 0; i < own_argument_count(function); i++)
      if (computes_with_inet(arguments[i]))
        return true;
    return false;
  }
  case Item::SUM_FUNC_ITEM: {
    auto *sum= static_cast<Item_sum *>(item);
    const bool counts= sum->get_arg_count() == 1 &&
                       (sum->sum_func() == Item_sum::COUNT_FUNC ||
                        sum->sum_func() == Item_sum::COUNT_DISTINCT_FUNC);
    for (uint i= 0; i < sum->get_arg_count(); i++)
      if (!(counts && is_inet_column(sum->get_arg(i))) &&
          computes_with_inet(sum->get_arg(i)))
        return true;
    return false;
  }
  default:
    break;
  }

  Inet_field_enumerator enumerator;
  walk_field_refs(item, &enumerator);
  return enumerator.found();
}

static bool selects_only_show_inet(SELECT_LEX *sl)
{
  SELECT_LEX_UNIT *unit= sl->master_unit();
  if (unit->first_select()->next_select())
    return false;
  return !unit->item ||
         unit->item->substype() == Item_subselect::EXISTS_SUBS;
}

static bool query_computes_with_inet_fields(THD *thd)
{
  for (SELECT_LEX *sl : resolved_selects(thd))
  {
    const bool shown= selects_only_show_inet(sl);
    List_iterator_fast<Item> items(sl->item_list);
    while (Item *item= items++)
      if (!(shown && is_inet_column(item)) && computes_with_inet(item))
        return true;
    if (computes_with_inet(sl->where) || computes_with_inet(sl->having))
      return true;
    for (ORDER *order= sl->group_list.first; order; order= order->next)
      if (!is_inet_column(*order->item) && computes_with_inet(*order->item))
        return true;
    for (ORDER *order= sl->order_list.first; order; order= order->next)
      if (computes_with_inet(*order->item))
        return true;
    if (any_window_key(sl, computes_with_inet) ||
        any_join_condition(sl, computes_with_inet))
      return true;
  }
  return false;
}

static bool is_enum_column(Item *item)
{
  item= item->real_item();
  if (item->type() != Item::FIELD_ITEM)
    return false;
  const Field *field= static_cast<Item_field *>(item)->field;
  return field && (field->real_type() == MYSQL_TYPE_ENUM ||
                   field->real_type() == MYSQL_TYPE_SET);
}

/* MariaDB sorts by the number of an ENUM or SET, also by that of MAX(it) */
static bool is_enum_key(Item *item)
{
  item= item->real_item();
  if (item->type() != Item::SUM_FUNC_ITEM)
    return is_enum_column(item);
  auto *sum= static_cast<Item_sum *>(item);
  return (sum->sum_func() == Item_sum::MIN_FUNC ||
          sum->sum_func() == Item_sum::MAX_FUNC) &&
         is_enum_column(sum->get_arg(0));
}

/* GROUP_CONCAT() with ORDER BY, whose keys follow the other arguments */
static size_t enum_keys_in_group_concat(Item *item)
{
  if (!item)
    return 0;
  size_t keys= 0;
  item= item->real_item();
  if (item->type() == Item::COND_ITEM)
  {
    List_iterator_fast<Item> arguments(
        *static_cast<Item_cond *>(item)->argument_list());
    while (Item *argument= arguments++)
      keys+= enum_keys_in_group_concat(argument);
  }
  else if (item->type() == Item::FUNC_ITEM)
  {
    auto *function= static_cast<Item_func *>(item);
    for (uint i= 0; i < function->argument_count(); i++)
      keys+= enum_keys_in_group_concat(function->arguments()[i]);
  }
  else if (item->type() == Item::SUM_FUNC_ITEM &&
           static_cast<Item_sum *>(item)->sum_func() ==
               Item_sum::GROUP_CONCAT_FUNC)
  {
    auto *sum= static_cast<Item_sum *>(item);
    for (uint i= 1; i < sum->get_arg_count(); i++)
      keys+= is_enum_column(sum->get_arg(i));
  }
  return keys;
}

static size_t count_enum_sort_keys(THD *thd)
{
  size_t keys= 0;
  for (SELECT_LEX *sl : resolved_selects(thd))
  {
    for (ORDER *order= sl->order_list.first; order; order= order->next)
      keys+= is_enum_key(*order->item) +
             enum_keys_in_group_concat(*order->item);
    /* The query itself is sorted by its groups then, see sort_rollup() */
    if (sl == thd->lex->first_select_lex() && !sl->next_select() &&
        sl->olap == ROLLUP_TYPE && !sl->order_list.first &&
        !(sl->options & SELECT_DISTINCT))
      for (ORDER *group= sl->group_list.first; group; group= group->next)
        keys+= is_enum_key(*group->item);
    List_iterator_fast<Item_window_func> functions(sl->window_funcs);
    while (const Item_window_func *function= functions++)
      for (ORDER *order= function->window_spec->order_list->first; order;
           order= order->next)
        keys+= is_enum_key(*order->item);
    List_iterator_fast<Item> items(sl->item_list);
    while (Item *item= items++)
      keys+= enum_keys_in_group_concat(item);
    keys+= enum_keys_in_group_concat(sl->having);
  }
  return keys;
}

static myduck::EnumColumns read_enum_columns(THD *thd)
{
  myduck::EnumColumns columns;
  for (TABLE_LIST *tbl= thd->lex->query_tables; tbl; tbl= tbl->next_global)
  {
    if (!tbl->table || tbl->is_view_or_derived())
      continue;
    const TABLE_SHARE *share= tbl->table->s;
    for (Field **f= tbl->table->field; *f; f++)
    {
      const Field *field= *f;
      if ((field->real_type() != MYSQL_TYPE_ENUM &&
           field->real_type() != MYSQL_TYPE_SET) ||
          !bitmap_is_set(tbl->table->read_set, field->field_index))
        continue;
      myduck::EnumColumn column;
      column.is_set= field->real_type() == MYSQL_TYPE_SET;
      if (tbl->table->file->ht != duckdb_hton)
      {
        columns.push_back(std::move(column));
        continue;
      }
      column.schema.assign(share->db.str, share->db.length);
      column.table.assign(share->table_name.str, share->table_name.length);
      column.column.assign(field->field_name.str, field->field_name.length);
      const TYPELIB *labels= myduck::labels_of(static_cast<const Field_enum *>(field));
      for (uint i= 0; i < labels->count; i++)
      {
        String label;
        uint errors;
        label.copy(labels->type_names[i], labels->type_lengths[i],
                   field->charset(), &my_charset_utf8mb4_bin, &errors);
        column.labels.emplace_back(label.ptr(), label.length());
      }
      columns.push_back(std::move(column));
    }
  }
  return columns;
}

static bool is_number_or_condition(Item *item)
{
  return item->cmp_type() != STRING_RESULT;
}

/* An ENUM or SET as a condition or compared with a number */
static bool takes_enum_as_number(Item *item)
{
  if (!item)
    return false;
  item= item->real_item();
  if (item->type() == Item::COND_ITEM)
  {
    List_iterator_fast<Item> arguments(
        *static_cast<Item_cond *>(item)->argument_list());
    while (Item *argument= arguments++)
      if (is_enum_column(argument) || takes_enum_as_number(argument))
        return true;
    return false;
  }
  if (item->type() == Item::SUM_FUNC_ITEM)
  {
    auto *sum= static_cast<Item_sum *>(item);
    for (uint i= 0; i < sum->get_arg_count(); i++)
      if (takes_enum_as_number(sum->get_arg(i)))
        return true;
    return false;
  }
  if (item->type() != Item::FUNC_ITEM)
    return false;
  auto *function= static_cast<Item_func *>(item);
  bool has_enum= false, has_number= false;
  for (uint i= 0; i < own_argument_count(function); i++)
  {
    Item *argument= function->arguments()[i];
    if (takes_enum_as_number(argument))
      return true;
    has_enum|= is_enum_key(argument);
    has_number|= is_number_or_condition(argument);
  }
  if (!has_enum)
    return false;
  switch (function->functype())
  {
  case Item_func::EQ_FUNC:
  case Item_func::EQUAL_FUNC:
  case Item_func::NE_FUNC:
  case Item_func::LT_FUNC:
  case Item_func::LE_FUNC:
  case Item_func::GE_FUNC:
  case Item_func::GT_FUNC:
  case Item_func::BETWEEN:
  case Item_func::IN_FUNC:
    return has_number;
  case Item_func::NOT_FUNC:
    return true;
  default:
    if (dynamic_cast<Item_func_truth *>(function))
      return true;
    return !strcmp(function->func_name(), "if") &&
           is_enum_column(function->arguments()[0]);
  }
}

static bool query_takes_enum_as_number(THD *thd)
{
  for (SELECT_LEX *sl : resolved_selects(thd))
  {
    List_iterator_fast<Item> items(sl->item_list);
    while (Item *item= items++)
      if (takes_enum_as_number(item))
        return true;
    for (Item *condition : {sl->where, sl->having})
      if (condition && (is_enum_column(condition) ||
                        takes_enum_as_number(condition)))
        return true;
    for (auto *keys : {&sl->group_list, &sl->order_list})
      for (ORDER *order= keys->first; order; order= order->next)
        if (takes_enum_as_number(*order->item))
          return true;
    if (any_window_key(sl, takes_enum_as_number) ||
        any_join_condition(sl, takes_enum_as_number))
      return true;
  }
  return false;
}

static bool is_exact_quotient(Item *item)
{
  item= item->real_item();
  if (item->result_type() != DECIMAL_RESULT)
    return false;
  if (item->type() == Item::FUNC_ITEM)
    return !strcmp(static_cast<Item_func *>(item)->func_name(), "/");
  if (item->type() != Item::SUM_FUNC_ITEM)
  if (item->type() == Item::WINDOW_FUNC_ITEM)
    return has_known_digits(
        static_cast<Item_window_func *>(item)->window_func());
    return false;
  const auto kind= static_cast<Item_sum *>(item)->sum_func();
  return kind == Item_sum::AVG_FUNC || kind == Item_sum::AVG_DISTINCT_FUNC;
  if (!strcmp(name, "round") || !strcmp(name, "truncate"))
  return amount->result_type() == STRING_RESULT &&
         (!amount->const_item() || has_fraction(amount));
    else if (!strcmp(name, "timestampdiff"))
      found= !std::all_of(arguments, arguments + 2, [](Item *time) {
        const auto type= time->field_type();
        return type == MYSQL_TYPE_DATE || type == MYSQL_TYPE_NEWDATE ||
               type == MYSQL_TYPE_DATETIME || type == MYSQL_TYPE_TIMESTAMP ||
               is_plain_datetime_constant(time);
      });
}

/* CONCAT(1/2) is 0.5000 in MariaDB; DuckDB does not know the digits */
static bool prints_quotient(Item *item)
{
  if (!item)
    return false;
  item= item->real_item();
  if (item->type() == Item::COND_ITEM)
  {
    List_iterator_fast<Item> arguments(
        *static_cast<Item_cond *>(item)->argument_list());
    while (Item *argument= arguments++)
      if (prints_quotient(argument))
        return true;
    return false;
  }
  Item **arguments= nullptr;
  uint count= 0;
  if (item->type() == Item::FUNC_ITEM)
  {
    arguments= static_cast<Item_func *>(item)->arguments();
    count= static_cast<Item_func *>(item)->argument_count();
  }
  else if (item->type() == Item::SUM_FUNC_ITEM)
  {
    arguments= static_cast<Item_sum *>(item)->arguments();
    count= static_cast<Item_sum *>(item)->argument_count();
  }
  const bool text= item->result_type() == STRING_RESULT &&
                   item->cmp_type() == STRING_RESULT;
  for (uint i= 0; i < count; i++)
    if ((text && is_exact_quotient(arguments[i])) ||
        prints_quotient(arguments[i]))
      return true;
  return false;
}

static bool query_prints_quotient(THD *thd)
{
  for (SELECT_LEX *sl : resolved_selects(thd))
  {
    List_iterator_fast<Item> items(sl->item_list);
    while (Item *item= items++)
      if (prints_quotient(item))
        return true;
    if (prints_quotient(sl->where) || prints_quotient(sl->having))
      return true;
  }
  return false;
}

/* DuckDB has the English names of days and months */
static bool query_names_days(THD *thd)
{
  if (thd->variables.lc_time_names == &my_locale_en_US)
    return false;
  std::string query(thd->query(), thd->query_length());
  std::transform(query.begin(), query.end(), query.begin(),
                 [](unsigned char c) { return (char) std::tolower(c); });
  for (const char *name :
       {"date_format", "from_unixtime", "dayname", "monthname"})
    if (query.find(name) != std::string::npos)
      return true;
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

/* SQL_CALC_FOUND_ROWS: DuckDB stops at the limit, and has to count then */
  if (!(thd->lex->first_select_lex()->options & OPTION_FOUND_ROWS))
    return false;
  if (has_session_row_limit(thd))
    return true;
  const SELECT_LEX *last= thd->lex->unit.global_parameters();
  return thd->lex->first_select_lex()->limit_params.explicit_limit ||
         (last && last->limit_params.explicit_limit);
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

/* Not a derived table, a child of a MERGE table or a table of a trigger */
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

/* DuckDB has it as text, or as DECIMAL(38) if the table is not its own */
static bool reads_long_decimal(const TABLE *table)
{
  const bool is_own= table->file->ht == duckdb_hton;
  for (Field **field= table->field; *field; field++)
    if (is_long_decimal(*field) &&
        bitmap_is_set(table->read_set, (*field)->field_index) &&
        (!is_own || is_decimal_text(*field) || !has_exact_decimals(table)))
      return true;
  return false;
}

static bool can_pushdown_to_duckdb(THD *thd,
                                   std::vector<std::string> &external_tables,
                                   bool &has_duckdb_table,
                                   bool allow_trailing_invisible)
{
  for (TABLE_LIST *tbl= first_source_table(thd); tbl; tbl= tbl->next_global)
  {
    if (!is_source_table(tbl))
      continue;

    if (reads_changing_column(tbl->table) || reads_long_decimal(tbl->table))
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

static bool has_unsupported_insert_select_clauses(THD *thd)
{
  return thd->lex->sql_command == SQLCOM_INSERT_SELECT &&
         (thd->lex->duplicates == DUP_UPDATE || thd->lex->has_returning());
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
  for a metadata/table lock the session never releases, and KILL on the
  session would not reach that THD.  Use the direct (RYOW) scan instead,
  reading the external table through the session's own locked handler.
*/
static bool use_direct_cross_engine_scan(THD *thd)
{
  return myduck::get_thd_cross_engine_ryow(thd) ||
         thd->locked_tables_mode != LTM_NONE;
}

/* The text of the condition is parsed again, so nothing may need escaping */
static bool is_plain_constant(Item *item)
{
  if (item->result_type() != STRING_RESULT)
    return true;
  StringBuffer<256> buffer;
  const String *text= item->val_str(&buffer);
  if (!text)
    return item->null_value;
  if (text->well_formed_length() != text->length())
    return false;
  for (uint32 i= 0; i < text->length(); i++)
  {
    const uchar c= (uchar) (*text)[i];
    if (c < ' ' || c == '\'' || c == '"' || c == '`' || c == '\\' || c == 127)
      return false;
  }
  return true;
}

static bool can_run_in_background_scan(Item *item, const TABLE *table)
{
  item= item->real_item();
  if (item->basic_const_item())
    return is_plain_constant(item);
  auto all= [table](Item **items, uint count) {
    for (uint i= 0; i < count; i++)
      if (!can_run_in_background_scan(items[i], table))
        return false;
    return true;
  };
  switch (item->type())
  {
  case Item::FIELD_ITEM:
    return static_cast<Item_field *>(item)->field &&
           static_cast<Item_field *>(item)->field->table == table;
  case Item::CACHE_ITEM: {
    Item *example= static_cast<Item_cache *>(item)->get_example();
    return example && can_run_in_background_scan(example, table);
  }
  case Item::COND_ITEM: {
    List_iterator_fast<Item> parts(
        *static_cast<Item_cond *>(item)->argument_list());
    while (Item *part= parts++)
      if (!can_run_in_background_scan(part, table))
        return false;
    return true;
  }
  case Item::FUNC_ITEM: {
    auto *function= static_cast<Item_func *>(item);
    switch (function->functype())
    {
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
    case Item_func::LIKE_FUNC:
    case Item_func::NOT_FUNC:
    case Item_func::NEG_FUNC:
      return all(function->arguments(), function->argument_count());
    case Item_func::UNKNOWN_FUNC:
      for (auto name : {"+", "-", "*", "/", "%", "div", "mod"})
        if (!strcmp(function->func_name(), name))
          return all(function->arguments(), function->argument_count());
      return false;
    default:
      return false;
    }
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

static void append_scan_condition(Item *cond, const TABLE *table,
                                  bool must_reject_null, std::string &text)
{
  if (!cond)
    return;
  if (cond->type() == Item::COND_ITEM &&
      static_cast<Item_cond *>(cond)->functype() == Item_func::COND_AND_FUNC)
  {
    List_iterator_fast<Item> parts(
        *static_cast<Item_cond *>(cond)->argument_list());
    while (Item *part= parts++)
      append_scan_condition(part, table, must_reject_null, text);
    return;
  }
  if (!can_run_in_background_scan(cond, table) ||
      (must_reject_null && !(cond->not_null_tables() & table->map)))
    return;
  StringBuffer<1024> part(&my_charset_utf8mb4_general_ci);
  cond->print(&part, enum_query_type(QT_ITEM_IDENT_DISABLE_DB_TABLE_NAMES |
                                     QT_NO_DATA_EXPANSION));
  text+= (text.empty() ? "(" : " AND (") +
         std::string(part.ptr(), part.length()) + ")";
}

static std::string external_scan_condition(TABLE_LIST *table)
{
  std::string text;
  if (table->select_lex)
    append_scan_condition(table->select_lex->where, table->table,
                          is_null_complemented(table), text);
  append_scan_condition(table->on_expr, table->table, false, text);
  return text;
}

static bool has_uncommitted_writes(THD *thd, const handlerton *engine)
{
  for (const Ha_trx_info *info= thd->transaction->all.ha_list; info;
       info= info->next())
    if (info->ht() == engine && info->is_trx_read_write())
      return true;
  return false;
}

/*
  Tables that the session must read itself: with LOCK TABLES or RYOW all of
  them, else those of an engine that its transaction has written to, its
  temporary tables and the target of an INSERT ... SELECT in an
  engine without transactions, which the statement keeps locked.
*/
static bool is_read_by_session(THD *thd, const TABLE_LIST *table)
{
  if (use_direct_cross_engine_scan(thd) ||
      table->table->s->tmp_table != NO_TMP_TABLE ||
      has_uncommitted_writes(thd, table->table->file->partition_ht()))
    return true;
  const TABLE_LIST *tables= thd->lex->query_tables;
  if (thd->lex->sql_command != SQLCOM_INSERT_SELECT || !tables->table ||
      tables->table->file->has_transactions())
    return false;
  /* A MERGE table is followed by its children. */
  auto belongs_to= [](const TABLE_LIST *part, const TABLE_LIST *whole) {
    return part->table && (part == whole || part->parent_l == whole);
  };
  for (const TABLE_LIST *read= tables; read; read= read->next_global)
    if (belongs_to(read, table))
      for (const TABLE_LIST *written= tables; written;
           written= written->next_global)
        if (belongs_to(written, tables) && written->table->s == read->table->s)
          return true;
  return false;
}

static bool duckdb_has_table(THD *thd, const TABLE_LIST *table)
{
  auto &context= *myduck::get_thd_context(thd)->get_connection().context;
  bool found= false;
  context.RunFunctionInTransaction([&]() {
    const duckdb::Identifier name(
        std::string(table->table_name.str, table->table_name.length));
    const std::string db(table->db.str, table->db.length);
    for (const auto &path :
         {duckdb::QualifiedName(duckdb::Identifier::InvalidCatalog(),
                                duckdb::Identifier(db), name),
          duckdb::QualifiedName(duckdb::Identifier::InvalidCatalog(),
                                duckdb::Identifier::InvalidSchema(), name)})
      found|= duckdb::Catalog::GetEntry(
                  context,
                  duckdb::EntryLookupInfo(duckdb::CatalogType::TABLE_ENTRY,
                                          path),
                  duckdb::OnEntryNotFound::RETURN_NULL) != nullptr;
  });
  return found;
}

static const char *external_name_conflict(THD *thd)
{
  TABLE_LIST *first= first_source_table(thd);
  for (TABLE_LIST *tbl= first; tbl; tbl= tbl->next_global)
  {
    if (!is_source_table(tbl) || tbl->table->file->ht == duckdb_hton)
      continue;
    if (duckdb_has_table(thd, tbl))
      return "DuckDB has another table with the name of an external table";
    for (TABLE_LIST *other= first; other; other= other->next_global)
      if (other != tbl && other->select_lex == tbl->select_lex &&
          !strcasecmp(other->alias.str, tbl->alias.str))
        return "two tables have the same name";
  }
  return nullptr;
}

/* Registers them with the thread-local replacement scan registry. */
static void register_external_tables(THD *thd)
{
  myduck::set_external_default_db(
      thd->db.str ? std::string(thd->db.str, thd->db.length) : std::string());
  for (TABLE_LIST *tbl= first_source_table(thd); tbl; tbl= tbl->next_global)
    if (is_source_table(tbl) && tbl->table->file->ht != duckdb_hton)
    {
      const std::string where= external_scan_condition(tbl);
      if (myduck::duckdb_log_options & LOG_DUCKDB_QUERY)
        sql_print_information("CROSS-ENGINE: WHERE for '%s': %s",
                              tbl->table_name.str, where.c_str());
      myduck::register_external_table(tbl->table, where,
                                      is_read_by_session(thd, tbl));
    }
}

/* Two texts each, and not one GREATEST() in another: each copies its arguments */
static bool has_text_extremes(THD *thd)
{
  auto is_extreme= [](Item *item) {
    item= item->real_item();
    if (item->type() != Item::FUNC_ITEM)
      return false;
    const char *name= static_cast<Item_func *>(item)->func_name();
    return !strcmp(name, "greatest") || !strcmp(name, "least");
  };
  bool found= false, others= false;
  auto visitor= [&](Item *item) {
    if (!is_extreme(item))
      return;
    auto *function= static_cast<Item_func *>(item->real_item());
    found= true;
    others|= function->argument_count() != 2;
    for (uint i= 0; i < function->argument_count(); i++)
    {
      Item *argument= function->arguments()[i]->real_item();
      others|= argument->result_type() != STRING_RESULT ||
               argument->cmp_type() != STRING_RESULT || is_extreme(argument) ||
               (argument->type() == Item::FIELD_ITEM &&
                static_cast<Item_field *>(argument)->field->real_type() !=
                    MYSQL_TYPE_VARCHAR);
    }
  };
  visit_all_items(thd, visitor);
  return found && !others;
}

static bool reads_rows(THD *thd)
{
  return (!thd->lex->describe || thd->lex->analyze_stmt) &&
         !(thd->stmt_arena && thd->stmt_arena->is_stmt_prepare());
}

static bool
duckdb_can_bind(THD *thd, const std::string &query, bool has_external_tables,
                duckdb::unique_ptr<duckdb::SQLStatement> &statement,
                myduck::EnumColumns &enums, std::string &error)
{
  const size_t enum_sort_keys= count_enum_sort_keys(thd);
  enums= read_enum_columns(thd);
  if (has_external_tables)
    register_external_tables(thd);
  const bool result= myduck::duckdb_can_bind(thd, query, statement, enums,
                                             enum_sort_keys, error);
  bool result= myduck::duckdb_can_bind(
  if (result && has_external_tables && reads_rows(thd) &&
      myduck::external_tables_have_incomplete_dates(thd))
  {
    error= "a date without a day or month, such as 0000-00-00";
    result= false;
  }
  if (has_external_tables)
    myduck::clear_external_tables();
  return result;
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
    if (query_computes_with_inet_fields(thd))
      return reject_select_pushdown(
          thd, "INET4 and INET6 columns are text in DuckDB");
    if (query_prints_quotient(thd))
      return reject_select_pushdown(
          thd, "the digits of a quotient or average are part of a text");
    if (query_names_days(thd))
      return reject_select_pushdown(thd, "names of lc_time_names");
    if (query_takes_enum_as_number(thd))
      return reject_select_pushdown(
          thd, "the query compares an ENUM or SET with a number");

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
      if (counts_in_mariadb(thd, true))
        return reject_select_pushdown(thd,
                                      "SQL_CALC_FOUND_ROWS with a row limit");
      if (const char *conflict= external_name_conflict(thd))
        return reject_select_pushdown(thd, conflict);
    }

    /* Do not push down queries with side-effects (e.g. user variables) */
    duckdb::unique_ptr<duckdb::SQLStatement> statement;
    if (!prepare_user_variable_statement(thd, query, statement))
      return reject_select_pushdown(thd, "user variables or side effects");
    std::string error;
    myduck::EnumColumns enums;
    if (!duckdb_can_bind(thd, query, !external_tables.empty(), statement,
                         enums, error))
      return reject_select_pushdown(thd, error.c_str());

    auto *handler=
        new ha_duckdb_select_handler(thd, sel_lex, sel_unit, std::move(query));
    handler->set_user_variable_statement(std::move(statement));
    handler->sort_by_number(std::move(enums));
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
    if (query_computes_with_inet_fields(thd))
      return reject_select_pushdown(
          thd, "INET4 and INET6 columns are text in DuckDB");
    if (query_prints_quotient(thd))
      return reject_select_pushdown(
          thd, "the digits of a quotient or average are part of a text");
    if (query_names_days(thd))
      return reject_select_pushdown(thd, "names of lc_time_names");
    if (query_takes_enum_as_number(thd))
      return reject_select_pushdown(
          thd, "the query compares an ENUM or SET with a number");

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
      if (counts_in_mariadb(thd, true))
        return reject_select_pushdown(thd,
                                      "SQL_CALC_FOUND_ROWS with a row limit");
      if (const char *conflict= external_name_conflict(thd))
        return reject_select_pushdown(thd, conflict);
    }

    duckdb::unique_ptr<duckdb::SQLStatement> statement;
    if (!prepare_user_variable_statement(thd, query, statement))
      return reject_select_pushdown(thd, "user variables or side effects");
    std::string error;
    myduck::EnumColumns enums;
    if (!duckdb_can_bind(thd, query, !external_tables.empty(), statement,
                         enums, error))
      return reject_select_pushdown(thd, error.c_str());

    auto *handler=
        new ha_duckdb_select_handler(thd, sel_unit, std::move(query));
    handler->set_user_variable_statement(std::move(statement));
    handler->sort_by_number(std::move(enums));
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

void report_duckdb_error(THD *thd, const std::string &error)
{
  if (thd->killed)
    thd->send_kill_message();
  else
    my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_INTERNAL_ERROR, error.c_str(),
             "DuckDB");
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

  std::string flush_error;
  if (myduck::get_thd_context(thd)->flush_appenders(flush_error))
  {
    report_duckdb_error(thd, flush_error);
    DBUG_RETURN(HA_ERR_INTERNAL_ERROR);
  }

  if (has_cross_engine)
    register_external_tables(thd);

  const std::string sql(query_string.ptr(), query_string.length());

  interruptible_ctx= myduck::get_thd_context(thd);

  std::string error;
  const myduck::SortedEnums sorted(enums);
  if (!has_cross_engine || !myduck::read_external_tables(thd, error))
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
  thd->limit_found_rows= returned_rows;
  /* The rows that OFFSET skipped count, too */
  Item *offset= thd->lex->unit.global_parameters()->limit_params.offset_limit;
  if (returned_rows && offset)
    thd->limit_found_rows+= offset->val_uint();

  current_chunk.reset();
  query_stream.reset();
  current_row_index= 0;
  end_interruptible();

  free_tmp_table(thd, table);
  table= 0;

  DBUG_RETURN(0);
}
