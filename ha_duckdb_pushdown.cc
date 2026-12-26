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
#include "duckdb_direct_dml.h"
#include "mariadb_statement.h"
#include "mariadb_checks.h"
#include "mariadb_compat.h"
#include "cross_engine_scan.h"
#include "ddl_convertor.h"
#include "duckdb_config.h"
#include "duckdb_log.h"
#include "mariadb_dialect.h"
#include "item_func.h"
#include "dml_convertor.h"
#include "item_cmpfunc.h"
#include "item_sum.h"
#include "item_windowfunc.h"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/storage/statistics/numeric_stats.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/sql_statement.hpp"
#include "duckdb/parser/statement/select_statement.hpp"

#include <cmath>
#include <thread>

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

static bool has_unresolved_item(SELECT_LEX *sl)
{
  auto is_unresolved= [](const Item *item) { return item && !item->fixed(); };
  List_iterator_fast<Item> items(sl->item_list);
  while (const Item *item= items++)
    if (is_unresolved(item))
      return true;
  List_iterator_fast<Window_spec> windows(sl->window_specs);
  while (const Window_spec *window= windows++)
    for (const auto *keys : {window->partition_list, window->order_list})
      for (const ORDER *key= keys ? keys->first : nullptr; key; key= key->next)
        if (is_unresolved(*key->item))
          return true;
  for (const auto *keys : {&sl->group_list, &sl->order_list})
    for (const ORDER *key= keys->first; key; key= key->next)
      if (is_unresolved(*key->item))
        return true;
  return is_unresolved(sl->where) || is_unresolved(sl->having) ||
         any_join_condition(sl, is_unresolved);
}

/**
  The SELECTs of a statement. A CTE that is used twice is copied, and MariaDB
  does not resolve a CTE in the copy that nothing uses: its items must not be
  asked for their types, and what is wrong with them is found in the original.
*/
static std::vector<SELECT_LEX *> resolved_selects(THD *thd)
{
  auto is_unresolved= [](SELECT_LEX *sl) {
    return !sl->join && has_unresolved_item(sl);
  };
  std::vector<SELECT_LEX *> selects;
  for (SELECT_LEX *sl= thd->lex->all_selects_list; sl;
       sl= sl->next_select_in_list())
  {
    /* Nothing is wrong with the literals of SELECT 1 UNION SELECT a alone */
    SELECT_LEX *part= sl->master_unit()->first_select();
    while (part && !is_unresolved(part))
      part= part->next_select();
    if (!part)
      selects.push_back(sl);
  }
  return selects;
}

static uint own_argument_count(const Item_func *function)
{
  return !strcmp(function->func_name(), "nullif") &&
                 function->argument_count() == 3
             ? 2
             : function->argument_count();
}

/* Calls the visitor for an item and all its arguments */
template <typename VISITOR>
static void visit_item(Item *item, VISITOR &visitor)
{
  if (!item)
    return;
  item= item->real_item();
  visitor(item);
  if (item->type() == Item::COND_ITEM)
  {
    List_iterator_fast<Item> arguments(
        *static_cast<Item_cond *>(item)->argument_list());
    while (Item *argument= arguments++)
      visit_item(argument, visitor);
  }
  else if (item->type() == Item::FUNC_ITEM)
  {
    auto *function= static_cast<Item_func *>(item);
    for (uint i= 0; i < own_argument_count(function); i++)
      visit_item(function->arguments()[i], visitor);
  }
  else if (item->type() == Item::SUM_FUNC_ITEM)
  {
    auto *sum= static_cast<Item_sum *>(item);
    for (uint i= 0; i < sum->get_arg_count(); i++)
      visit_item(sum->get_arg(i), visitor);
  }
  else if (item->type() == Item::WINDOW_FUNC_ITEM)
    visit_item(static_cast<Item_window_func *>(item)->window_func(), visitor);
}

/* Calls the visitor for all items of a statement */
template <typename VISITOR>
static void visit_all_items(THD *thd, VISITOR &visitor)
{
  auto visit= [&](Item *item) {
    visit_item(item, visitor);
    return false;
  };
  for (SELECT_LEX *sl : resolved_selects(thd))
  {
    List_iterator_fast<Item> items(sl->item_list);
    while (Item *item= items++)
      visit(item);
    visit(sl->where);
    visit(sl->having);
    for (auto *keys : {&sl->group_list, &sl->order_list})
      for (ORDER *order= keys->first; order; order= order->next)
        visit(*order->item);
    any_window_key(sl, visit);
    any_join_condition(sl, visit);
  }
}

static bool query_references_invisible_fields(THD *thd)
{
  Invisible_field_enumerator enumerator(thd);
  auto inspect= [&](Item *item) {
    if (item && !enumerator.found())
      walk_field_refs(item, &enumerator);
    return enumerator.found();
  };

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

/* INET4 and INET6 are text in DuckDB and BIT is a BLOB: only good to show */
static bool is_opaque_type(const Type_handler *handler)
{
  return is_inet_type(handler) || handler == &type_handler_bit;
}

static bool is_opaque_field(const Field *field)
{
  return is_inet_field(field) || field->real_type() == MYSQL_TYPE_BIT;
}

class Opaque_field_enumerator : public Field_enumerator
{
public:
  void visit_field(Item_field *item) override
  {
    if (item->field && is_opaque_field(item->field))
      m_found= true;
  }

  const bool &found() const { return m_found; }

private:
  bool m_found= false;
};

static bool is_opaque_column(Item *item)
{
  Item *real= item->real_item();
  return real->type() == Item::FIELD_ITEM &&
         is_opaque_type(real->type_handler());
}

class Long_decimal_enumerator : public Field_enumerator
{
public:
  void visit_field(Item_field *item) override
  {
    found|= item->field && is_long_decimal(item->field);
  }
  bool found= false;
};

/* DuckDB has 38 digits for a product, and all of its scale count */
static bool is_long_product(Item *a, Item *b)
{
  if (a->decimals + b->decimals <= 18)
    return false;
  Long_decimal_enumerator enumerator;
  for (Item *factor : {a, b})
    myduck::walk_with_subqueries(
        factor, &Item::enumerate_field_refs_processor,
        static_cast<Field_enumerator *>(&enumerator));
  return enumerator.found;
}

/* bit_column = b'101', where both have the same number of bytes in DuckDB */
static bool compares_bits_only(const Item_func *function)
{
  Item **begin= function->arguments(), **end= begin + function->argument_count();
  switch (function->functype())
  {
  case Item_func::EQ_FUNC:
  case Item_func::NE_FUNC:
  case Item_func::IN_FUNC:
    break;
  default:
    return false;
  }
  if (!is_opaque_column(*begin) || (*begin)->type_handler() != &type_handler_bit)
    return false;
  const uint32 bytes=
      static_cast<Item_field *>((*begin)->real_item())->field->pack_length();
  return std::all_of(begin + 1, end, [&](Item *item) {
    item= item->real_item();
    StringBuffer<64> buffer;
    const String *text= dynamic_cast<Item_hex_hybrid *>(item)
                            ? item->val_str(&buffer)
                            : nullptr;
    return text && text->length() == bytes;
  });
}

static bool computes_with_opaque(Item *item)
{
  if (!item)
    return false;
  item= item->real_item();
  if (is_opaque_type(item->type_handler()))
    return true;

  switch (item->type())
  {
  case Item::COND_ITEM: {
    List_iterator_fast<Item> arguments(
        *static_cast<Item_cond *>(item)->argument_list());
    while (Item *argument= arguments++)
      if (computes_with_opaque(argument))
        return true;
    return false;
  }
  case Item::FUNC_ITEM: {
    auto *function= static_cast<Item_func *>(item);
    Item **arguments= function->arguments();
    const uint count= function->argument_count();
    const auto type= function->functype();
    if ((type == Item_func::ISNULL_FUNC || type == Item_func::ISNOTNULL_FUNC) &&
        count == 1 && is_opaque_column(arguments[0]))
      return false;
    if (type == Item_func::EQ_FUNC && count == 2 &&
        is_opaque_column(arguments[0]) && is_opaque_column(arguments[1]) &&
        arguments[0]->type_handler() == arguments[1]->type_handler() &&
        arguments[0]->max_length == arguments[1]->max_length)
      return false;
    if (compares_bits_only(function))
      return false;
    for (uint i= 0; i < own_argument_count(function); i++)
      if (computes_with_opaque(arguments[i]))
        return true;
    return false;
  }
  case Item::SUM_FUNC_ITEM: {
    auto *sum= static_cast<Item_sum *>(item);
    const bool counts= sum->get_arg_count() == 1 &&
                       (sum->sum_func() == Item_sum::COUNT_FUNC ||
                        sum->sum_func() == Item_sum::COUNT_DISTINCT_FUNC);
    for (uint i= 0; i < sum->get_arg_count(); i++)
      if (!(counts && is_opaque_column(sum->get_arg(i))) &&
          computes_with_opaque(sum->get_arg(i)))
        return true;
    return false;
  }
  default:
    break;
  }

  Opaque_field_enumerator enumerator;
  walk_field_refs(item, &enumerator);
  return enumerator.found();
}

static bool selects_only_show_opaque(SELECT_LEX *sl)
{
  SELECT_LEX_UNIT *unit= sl->master_unit();
  if (unit->first_select()->next_select())
    return false;
  return !unit->item ||
         unit->item->substype() == Item_subselect::EXISTS_SUBS;
}

static bool query_computes_with_opaque_fields(THD *thd)
{
  for (SELECT_LEX *sl : resolved_selects(thd))
  {
    const bool shown= selects_only_show_opaque(sl);
    List_iterator_fast<Item> items(sl->item_list);
    while (Item *item= items++)
      if (!(shown && is_opaque_column(item)) && computes_with_opaque(item))
        return true;
    if (computes_with_opaque(sl->where) || computes_with_opaque(sl->having))
      return true;
    for (ORDER *order= sl->group_list.first; order; order= order->next)
      if (!is_opaque_column(*order->item) && computes_with_opaque(*order->item))
        return true;
    /* The bytes of a BIT have the order of its numbers */
    for (ORDER *order= sl->order_list.first; order; order= order->next)
      if (!(is_opaque_column(*order->item) &&
            (*order->item)->type_handler() == &type_handler_bit) &&
          computes_with_opaque(*order->item))
        return true;
    if (any_window_key(sl, computes_with_opaque) ||
        any_join_condition(sl, computes_with_opaque))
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

static bool has_known_digits(Item *item);

/* The columns of a derived table or subquery */
static bool has_known_digits(SELECT_LEX_UNIT *unit, uint column)
{
  if (!unit)
    return false;
  for (SELECT_LEX *sl= unit->first_select(); sl; sl= sl->next_select())
  {
    if (column >= sl->item_list.elements ||
        !has_known_digits(sl->item_list.elem(column)))
      return false;
  }
  return true;
}

/*
  Whether DuckDB calculates this as DECIMAL with the same digits. It has
  quotients and averages as DOUBLE, also in all that is made of them.
*/
static bool has_known_digits(Item *item)
{
  item= item->real_item();
  if (item->result_type() == INT_RESULT || item->basic_const_item())
    return true;
  if (item->result_type() != DECIMAL_RESULT)
    return false;
  if (item->type() == Item::FIELD_ITEM)
  {
    const Field *field= static_cast<Item_field *>(item)->field;
    if (!field)
      return false;
    TABLE_LIST *table= field->table->pos_in_table_list;
    /* It is made of its own columns */
    if (table && table->is_recursive_with_table())
      return false;
    return !table || !table->is_view_or_derived() ||
           has_known_digits(table->get_unit(), field->field_index);
  }
  if (item->type() == Item::SUBSELECT_ITEM)
    return has_known_digits(static_cast<Item_subselect *>(item)->unit, 0);
  if (item->type() == Item::SUM_FUNC_ITEM)
  {
    auto *sum= static_cast<Item_sum *>(item);
    switch (sum->sum_func())
    {
    case Item_sum::SUM_FUNC:
    case Item_sum::SUM_DISTINCT_FUNC:
    case Item_sum::MIN_FUNC:
    case Item_sum::MAX_FUNC:
      return has_known_digits(sum->get_arg(0));
    default:
      return false;
    }
  }
  if (item->type() == Item::WINDOW_FUNC_ITEM)
    return has_known_digits(
        static_cast<Item_window_func *>(item)->window_func());
  if (item->type() != Item::FUNC_ITEM)
    return false;
  auto *function= static_cast<Item_func *>(item);
  const char *name= function->func_name();
  if (!strcmp(name, "decimal_typecast") || !strcmp(name, "floor") ||
      !strcmp(name, "ceiling"))
    return true;
  if (!strcmp(name, "round") || !strcmp(name, "truncate"))
  {
    Item *digits= function->arguments()[1];
    return digits->const_item() &&
           (digits->val_int() == 0 ||
            has_known_digits(function->arguments()[0]));
  }
  uint first= 0;
  if (!strcmp(name, "if"))
    first= 1;
  else
  {
    bool passes= false;
    for (const char *passing : {"+", "-", "*", "ifnull", "coalesce", "nullif",
                                "abs", "greatest", "least", "case"})
      passes|= !strcmp(name, passing);
    if (!passes)
      return false;
  }
  for (uint i= first; i < function->argument_count(); i++)
    if (!has_known_digits(function->arguments()[i]))
      return false;
  return true;
}

/* 5.0000000000 in MariaDB, a DOUBLE in DuckDB */
static bool is_median(Item *item)
{
  return item->type() == Item::WINDOW_FUNC_ITEM &&
         static_cast<Item_window_func *>(item)->window_func()->sum_func() ==
             Item_sum::PERCENTILE_CONT_FUNC;
}

static bool has_hidden_digits(Item *item)
{
  const bool is_direct= item->type() == Item::FUNC_ITEM;
  item= item->real_item();
  /* DATETIME(6): DuckDB leaves out zeros at the end */
  if (item->cmp_type() == TIME_RESULT)
    return item->decimals > 0;
  if (is_median(item))
    return true;
  if (item->result_type() != DECIMAL_RESULT)
    return false;
  /* rewrite_rounded_text() prints these, but not a column of a derived table */
  if (is_direct)
  {
    auto *function= static_cast<Item_func *>(item);
    if (!strcmp(function->func_name(), "round") &&
        function->arguments()[1]->const_item())
      return false;
  }
  return !has_known_digits(item);
}

/* SELECT a/2 UNION SELECT 'x' */
static bool unites_quotient_with_text(SELECT_LEX *first)
{
  if (!first->next_select() || first->master_unit()->first_select() != first)
    return false;
  std::vector<bool> text(first->item_list.elements),
      hidden(first->item_list.elements);
  for (SELECT_LEX *sl= first; sl; sl= sl->next_select())
  {
    List_iterator_fast<Item> items(sl->item_list);
    for (size_t i= 0; Item *item= items++; i++)
    {
      if (i >= text.size())
        return false;
      if (item->result_type() == STRING_RESULT &&
          item->cmp_type() == STRING_RESULT)
        text[i]= true;
      else if (has_hidden_digits(item))
        hidden[i]= true;
      if (text[i] && hidden[i])
        return true;
    }
  }
  return false;
}

static bool has_fraction(Item *constant)
{
  StringBuffer<64> buffer;
  const String *text= constant->val_str(&buffer);
  return text && memchr(text->ptr(), '.', text->length());
}

/* DuckDB cuts the fraction of an INTERVAL off and knows no '1-2' YEAR_MONTH */
static bool is_other_interval(const Item_date_add_interval *add)
{
  Item *amount= add->arguments()[1];
  if (add->int_type > INTERVAL_MICROSECOND ||
      amount->result_type() == REAL_RESULT ||
      (amount->result_type() == DECIMAL_RESULT && amount->decimals &&
       !amount->basic_const_item()))
    return true;
  return amount->result_type() == STRING_RESULT &&
         (!amount->const_item() || has_fraction(amount));
}

/*
  '2024-02-29' or '2024-02-29 12:34:56' that is a date of the calendar:
  MariaDB and DuckDB read it as the same time, in any SQL mode
*/
static bool is_plain_datetime_constant(Item *item)
{
  if (!item->const_item() || item->result_type() != STRING_RESULT)
    return false;
  StringBuffer<64> buffer;
  const String *text= item->val_str(&buffer);
  if (!text || item->null_value)
    return false;
  const char *chars= text->ptr();
  const size_t length= text->length();
  if (length != 10 && length != 19)
    return false;
  auto number= [&](size_t from, size_t count, uint &value) {
    value= 0;
    for (size_t i= from; i < from + count; i++)
    {
      if (chars[i] < '0' || chars[i] > '9')
        return false;
      value= value * 10 + (chars[i] - '0');
    }
    return true;
  };
  uint year, month, day, hour= 0, minute= 0, second= 0;
  if (!number(0, 4, year) || chars[4] != '-' || !number(5, 2, month) ||
      chars[7] != '-' || !number(8, 2, day) || year < 1 || month < 1 ||
      month > 12)
    return false;
  static const uint days_of_month[]= {31, 28, 31, 30, 31, 30,
                                      31, 31, 30, 31, 30, 31};
  const bool leap= year % 4 == 0 && (year % 100 || year % 400 == 0);
  if (day < 1 || day > days_of_month[month - 1] + (month == 2 && leap))
    return false;
  if (length == 10)
    return true;
  return chars[10] == ' ' && number(11, 2, hour) && chars[13] == ':' &&
         number(14, 2, minute) && chars[16] == ':' && number(17, 2, second) &&
         hour < 24 && minute < 60 && second < 60;
}

static bool query_mentions(THD *thd, std::initializer_list<const char *> names)
{
  std::string query(thd->query(), thd->query_length());
  std::transform(query.begin(), query.end(), query.begin(),
                 [](unsigned char c) { return (char) std::tolower(c); });
  return std::any_of(names.begin(), names.end(), [&](const char *name) {
    return query.find(name) != std::string::npos;
  });
}

static bool hides_unsigned(Item *item)
{
  item= item->real_item();
  if (item->result_type() == STRING_RESULT)
    return true;
  if (!item->unsigned_flag || item->result_type() != INT_RESULT ||
      item->type() == Item::FIELD_ITEM)
    return false;
  if (item->type() == Item::WINDOW_FUNC_ITEM)
    item= static_cast<Item_window_func *>(item)->window_func();
  if (item->type() == Item::SUM_FUNC_ITEM)
  {
    auto *sum= static_cast<Item_sum *>(item);
    return !sum->get_arg_count() || hides_unsigned(sum->get_arg(0));
  }
  if (item->type() != Item::FUNC_ITEM)
    return !item->basic_const_item();
  auto *function= static_cast<Item_func *>(item);
  /* Always 64 bits without a sign in DuckDB, too */
  for (const char *bits : {"^", "&", "|", "<<", ">>"})
    if (!strcmp(function->func_name(), bits))
      return false;
  bool passes= false;
  for (const char *passing : {"+", "-", "*"})
    passes|= !strcmp(function->func_name(), passing);
  for (uint i= 0; passes && i < function->argument_count(); i++)
    passes= !hides_unsigned(function->arguments()[i]);
  return !passes;
}

static bool is_unsigned_bigint(Item *item)
{
  return item->unsigned_flag && item->result_type() == INT_RESULT &&
         item->max_length > MY_INT32_NUM_DECIMAL_DIGITS;
}

/* y = 99 is y = 1999 for a YEAR */
static bool is_year_comparison(Item_func *function)
{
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
    break;
  default:
    return false;
  }
  bool year= false, small= false;
  for (uint i= 0; i < function->argument_count(); i++)
  {
    Item *argument= function->arguments()[i];
    year|= argument->cols() == 1 &&
           argument->type_handler()->field_type() == MYSQL_TYPE_YEAR;
  }
  for (uint i= 0; year && i < function->argument_count(); i++)
  {
    Item *argument= function->arguments()[i];
    /* MariaDB has made 1999 of the 99 in year_column = 99 already */
    small|= argument->const_item() && !argument->with_subquery() &&
            argument->real_item()->val_int() < 100;
  }
  return year && small;
}

/* All rows differ then */
static bool selects_primary_keys(SELECT_LEX *sl)
{
  if (sl->group_list.elements)
    return false;
  auto is_selected= [&](const Field *field) {
    List_iterator_fast<Item> items(sl->item_list);
    while (Item *item= items++)
    {
      item= item->real_item();
      if (item->type() == Item::FIELD_ITEM &&
          static_cast<Item_field *>(item)->field == field)
        return true;
    }
    return false;
  };
  for (const TABLE_LIST *tbl= sl->get_table_list(); tbl; tbl= tbl->next_local)
  {
    const TABLE *table= tbl->table;
    if (!table || tbl->nested_join || tbl->is_view_or_derived() ||
        table->s->primary_key == MAX_KEY)
      return false;
    const KEY &key= table->key_info[table->s->primary_key];
    for (uint i= 0; i < key.user_defined_key_parts; i++)
      if (!is_selected(key.key_part[i].field))
        return false;
  }
  return true;
}

/* SELECT DISTINCT a ... ORDER BY b: any b of the rows with this a */
static bool sorts_distinct_rows_by_others(THD *thd)
{
  for (SELECT_LEX *sl : resolved_selects(thd))
    if ((sl->options & SELECT_DISTINCT) && !selects_primary_keys(sl))
      for (const ORDER *order= sl->order_list.first; order; order= order->next)
        if (!order->in_field_list && !(*order->item)->const_item())
          return true;
  return false;
}

/* A YEAR(2) has another value in MariaDB, too: 99 is 1999 */
static bool is_two_digit_year(const Field *field)
{
  return field->type() == MYSQL_TYPE_YEAR && field->field_length != 4;
}

static bool reads_zerofill(const TABLE *table, bool &two_digit_year)
{
  bool found= false;
  for (Field **field= table->field; *field; field++)
    /* A YEAR has the flag, too, but always four digits, unless it is a YEAR(2) */
    if (((*field)->flags & ZEROFILL_FLAG) &&
        ((*field)->type() != MYSQL_TYPE_YEAR || is_two_digit_year(*field)) &&
        bitmap_is_set(table->read_set, (*field)->field_index))
    {
      found= true;
      two_digit_year|= is_two_digit_year(*field);
    }
  return found;
}

static bool is_zerofill_column(Item *item)
{
  item= item->real_item();
  if (item->type() != Item::FIELD_ITEM)
    return false;
  const Field *field= static_cast<Item_field *>(item)->field;
  return field && (field->flags & ZEROFILL_FLAG) &&
         (field->type() != MYSQL_TYPE_YEAR || is_two_digit_year(field));
}

/*
  A ZEROFILL column has its leading zeros only where its value is shown or
  made a text. Comparisons, calculations and sums give plain numbers, as DuckDB
  does for the same column without ZEROFILL.
*/
static bool shows_zerofill(THD *thd)
{
  bool reads= false, shown= false;
  for (const TABLE_LIST *tbl= thd->lex->query_tables; tbl; tbl= tbl->next_global)
    reads|= tbl->table && !tbl->is_view_or_derived() &&
            reads_zerofill(tbl->table, shown);
  if (!reads || shown)
    return shown;
  bool has_groups= false;
  for (SELECT_LEX *sl : resolved_selects(thd))
  {
    has_groups|= sl->group_list.elements || sl->master_unit()->item ||
                 sl->master_unit()->derived;
    List_iterator_fast<Item> items(sl->item_list);
    while (Item *item= items++)
      shown|= is_zerofill_column(item);
  }
  auto is_number_function= [](Item_func *function) {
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
      return true;
    default:
      break;
    }
    const char *name= function->func_name();
    for (const char *known : {"+", "-", "*", "/", "%", "div", "mod", "&", "|",
                              "^", "<<", ">>"})
      if (!strcmp(name, known))
        return function->functype() != Item_func::NEG_FUNC;
    return false;
  };
  auto visitor= [&](Item *item) {
    if (shown)
      return;
    Item **arguments= nullptr;
    uint count= 0;
    if (item->type() == Item::FUNC_ITEM)
    {
      auto *function= static_cast<Item_func *>(item);
      if (is_number_function(function))
        return;
      arguments= function->arguments();
      count= function->argument_count();
    }
    else if (item->type() == Item::SUM_FUNC_ITEM)
    {
      auto *sum= static_cast<Item_sum *>(item);
      switch (sum->sum_func())
      {
      /* MAX() has zeros only in a temporary table */
      case Item_sum::MIN_FUNC:
      case Item_sum::MAX_FUNC:
        if (has_groups)
          break;
        return;
      case Item_sum::COUNT_FUNC:
      case Item_sum::COUNT_DISTINCT_FUNC:
      case Item_sum::SUM_FUNC:
      case Item_sum::SUM_DISTINCT_FUNC:
      case Item_sum::AVG_FUNC:
      case Item_sum::AVG_DISTINCT_FUNC:
      case Item_sum::STD_FUNC:
      case Item_sum::VARIANCE_FUNC:
        return;
      default:
        break;
      }
      arguments= sum->arguments();
      count= sum->get_arg_count();
    }
    for (uint i= 0; i < count; i++)
      shown|= is_zerofill_column(arguments[i]);
  };
  visit_all_items(thd, visitor);
  return shown;
}

/*
  a IN (SELECT b ...) with two collations: MariaDB refuses that or takes one
  collation for IN and the other for NOT IN
*/
static bool compares_two_collations(Item_func *function)
{
  if (function->argument_count() != 2)
    return false;
  Item *left= function->arguments()[0]->real_item();
  Item *right= function->arguments()[1]->real_item();
  if (right->type() != Item::SUBSELECT_ITEM)
    std::swap(left, right);
  Item_subselect *in= dynamic_cast<Item_in_subselect *>(right);
  /* a > ANY (SELECT b ...) */
  if (!in)
    in= dynamic_cast<Item_maxmin_subselect *>(right);
  if (!in)
    return false;
  bool has_sets= false;
  for (SELECT_LEX *sl= in->unit->first_select(); sl; sl= sl->next_select())
    has_sets|= sl->get_linkage() == INTERSECT_TYPE ||
               sl->get_linkage() == EXCEPT_TYPE;
  List_iterator_fast<Item> columns(in->unit->first_select()->item_list);
  for (uint i= 0; Item *column= columns++; i++)
  {
    Item *value= left->cols() > 1 ? left->element_index(i) : left;
    if (i >= left->cols())
      break;
    if (value->result_type() == STRING_RESULT &&
        value->cmp_type() == STRING_RESULT &&
        column->result_type() == STRING_RESULT &&
        column->cmp_type() == STRING_RESULT &&
        (has_sets || (value->collation.derivation < DERIVATION_COERCIBLE &&
                      column->collation.derivation < DERIVATION_COERCIBLE)) &&
        value->collation.collation != column->collation.collation)
      return true;
  }
  return false;
}

/* The quotient of a DECIMAL column can have more than 38 digits */
static bool is_long_quotient(THD *thd, Item *dividend)
{
  dividend= dividend->real_item();
  if (dividend->type() == Item::SUM_FUNC_ITEM &&
      static_cast<Item_sum *>(dividend)->get_arg_count())
    dividend= static_cast<Item_sum *>(dividend)->get_arg(0)->real_item();
  if (dividend->type() != Item::FIELD_ITEM ||
      dividend->result_type() != DECIMAL_RESULT)
    return false;
  return dividend->decimal_int_part() + dividend->decimals +
             thd->variables.div_precincrement >
         38;
}

static bool is_json_extract(Item *item)
{
  item= item->real_item();
  return item->type() == Item::FUNC_ITEM &&
         !strcmp(static_cast<Item_func *>(item)->func_name(), "json_extract");
}

/* MariaDB says that ROUND(1000, 1) has four digits, too few for 1000.0 */
static bool uses_short_round(const Item_func *function)
{
  if (function->result_type() != DECIMAL_RESULT)
    return false;
  return std::any_of(
      function->arguments(), function->arguments() + function->argument_count(),
      [](Item *item) {
        item= item->real_item();
        if (item->type() != Item::FUNC_ITEM || !item->const_item())
          return false;
        auto *round= static_cast<Item_func *>(item);
        return (!strcmp(round->func_name(), "round") ||
                !strcmp(round->func_name(), "truncate")) &&
               round->arguments()[0]->result_type() == INT_RESULT &&
               round->arguments()[1]->val_int() >
                   (longlong) round->arguments()[0]->decimals;
      });
}

static bool compares_values(const Item_func *function)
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
  case Item_func::BETWEEN:
  case Item_func::IN_FUNC:
  case Item_func::ISNULL_FUNC:
  case Item_func::ISNOTNULL_FUNC:
    return true;
  default:
    return false;
  }
}

/* 'A ' = 'a' */
static bool compares_constants_by_collation(const Item_func *function)
{
  if (!compares_values(function) && strcmp(function->func_name(), "nullif"))
    return false;
  auto read= [](Item *item, std::string &value) {
    item= item->real_item();
    if (!item->basic_const_item() || item->result_type() != STRING_RESULT)
      return false;
    StringBuffer<64> buffer;
    const String *text= item->val_str(&buffer);
    if (text)
      value.assign(text->ptr(), text->length());
    return text != nullptr;
  };
  auto sign= [](int order) { return (order > 0) - (order < 0); };
  std::string first, other;
  if (function->argument_count() < 2 || !read(function->arguments()[0], first))
    return false;
  CHARSET_INFO *collation= function->arguments()[0]->collation.collation;
  for (uint i= 1; i < function->argument_count(); i++)
    if (read(function->arguments()[i], other) &&
        sign(first.compare(other)) !=
            sign(collation->strnncollsp(first.data(), first.size(),
                                        other.data(), other.size())))
      return true;
  return false;
}

/*
  nullif('A ', 'a') and if('A ' = 'a', b, c): DuckDB calculates the comparison by
  bytes before the rewriter of the plan sees it
*/
static bool needs_constants_compared(const Item_func *function)
{
  return (!strcmp(function->func_name(), "nullif") &&
          compares_constants_by_collation(function)) ||
         std::any_of(function->arguments(),
                     function->arguments() + function->argument_count(),
                     [](Item *item) {
                       item= item->real_item();
                       return item->type() == Item::FUNC_ITEM &&
                              compares_constants_by_collation(
                                  static_cast<Item_func *>(item));
                     });
}

/* ~a + 3 is ~(a + 3) in DuckDB, and 3 + ~a & 1 is 3 + (~a & 1) */
static bool negates_bits_first(const Item_func *function)
{
  const char *name= function->func_name();
  if (function->argument_count() != 2 ||
      !std::any_of(function->arguments(), function->arguments() + 2,
                   [](Item *item) {
                     item= item->real_item();
                     return item->type() == Item::FUNC_ITEM &&
                            !strcmp(static_cast<Item_func *>(item)->func_name(),
                                    "~");
                   }))
    return false;
  for (const char *other : {"+", "-", "*", "/", "%", "mod", "div", "^"})
    if (!strcasecmp(name, other))
      return true;
  return false;
}

static bool is_arithmetic(const Item_func *function)
{
  for (const char *name : {"+", "-", "*", "/", "%", "mod", "div", "&", "|", "^",
                           "~", "<<", ">>"})
    if (!strcasecmp(function->func_name(), name))
      return true;
  return false;
}

/*
  a || b * 2 is (a || b) * 2 in MariaDB, and a = b <=> c is (a = b) <=> c. DuckDB
  groups them in another way.
*/
static bool groups_in_another_way(THD *thd, const Item_func *function)
{
  auto joins= [&](const Item_func *a, const Item_func *b) {
    return ((thd->variables.sql_mode & MODE_PIPES_AS_CONCAT) &&
            !strncmp(a->func_name(), "concat", 6) && is_arithmetic(b)) ||
           (a->functype() == Item_func::EQUAL_FUNC &&
            (compares_values(b) || b->functype() == Item_func::LIKE_FUNC));
  };
  for (uint i= 0; i < function->argument_count(); i++)
  {
    Item *item= function->arguments()[i]->real_item();
    if (item->type() != Item::FUNC_ITEM)
      continue;
    const auto *argument= static_cast<Item_func *>(item);
    if (joins(function, argument) || joins(argument, function))
      return true;
  }
  return false;
}

/* tinyint_column = b'1': a number in MariaDB, text in DuckDB */
static bool compares_with_bits(const Item_func *function)
{
  Item **begin= function->arguments(), **end= begin + function->argument_count();
  return compares_values(function) && !compares_bits_only(function) &&
         std::any_of(begin, end,
                     [](Item *item) {
                       return dynamic_cast<Item_hex_hybrid *>(item->real_item());
                     }) &&
         std::any_of(begin, end, [](Item *item) {
           return item->cmp_type() != STRING_RESULT;
         });
}

/**
  Whether a column has a value that is not suitable, or that is not known
  @param condition  with @ for the name of the column
*/
static bool may_have(THD *thd, const Field *field, const std::string &condition)
{
  const TABLE *table= field->table;
  auto *ctx= myduck::get_thd_context(thd);
  if (!table || !table->file || table->file->ht != duckdb_hton ||
      ctx->has_buffered_rows())
    return true;
  auto found= myduck::duckdb_query(
      ctx->get_connection(),
      "SELECT 1 FROM " + quote_duckdb_identifier(table->s->db.str) + "." +
          quote_duckdb_identifier(table->s->table_name.str) + " WHERE " +
          duckdb::StringUtil::Replace(
              condition, "@", quote_duckdb_identifier(field->field_name.str)) +
          " LIMIT 1");
  if (found->HasError())
    return true;
  auto rows= found->Fetch();
  return rows && rows->size();
}

/* An average has the digits of its argument, and these say too few of them */
static bool averages_long_numbers(THD *thd, const Item_sum *sum)
{
  if (sum->sum_func() != Item_sum::AVG_FUNC &&
      sum->sum_func() != Item_sum::AVG_DISTINCT_FUNC)
    return false;
  bool found= false;
  auto visitor= [&](Item *item) {
    if (item->type() != Item::FUNC_ITEM)
      return;
    auto *function= static_cast<Item_func *>(item);
    found|= !strcmp(function->func_name(), "yearweek");
    for (const auto &[name, condition] :
         {std::pair("bit_count", "bit_count(@) > 9"),
          std::pair("ord", "unicode(@) > 2047")})
      if (!strcmp(function->func_name(), name))
      {
        Item *argument= function->arguments()[0]->real_item();
        found|= sum->get_arg(0)->real_item() != item ||
                argument->type() != Item::FIELD_ITEM ||
                may_have(thd, static_cast<Item_field *>(argument)->field,
                         condition);
      }
    /* 838:00:00 */
    if (!strcmp(function->func_name(), "hour"))
    {
      Item *time= function->arguments()[0]->real_item();
      const auto type= time->field_type();
      found|= type != MYSQL_TYPE_DATE && type != MYSQL_TYPE_NEWDATE &&
              type != MYSQL_TYPE_DATETIME && type != MYSQL_TYPE_TIMESTAMP &&
              (type != MYSQL_TYPE_TIME || time->type() != Item::FIELD_ITEM ||
               may_have(thd, static_cast<Item_field *>(time)->field,
                        "@ > TIME '23:59:59.999999'"));
    }
  };
  visit_item(const_cast<Item_sum *>(sum)->get_arg(0), visitor);
  return found;
}

/* A column of UUIDs has no such value, but DuckDB fails to convert it */
static bool compares_with_no_uuid(const Item_func *function)
{
  if (!compares_values(function))
    return false;
  Item **begin= function->arguments(), **end= begin + function->argument_count();
  return std::any_of(begin, end,
                     [](Item *item) {
                       const Name name= item->type_handler()->name();
                       return name.length() == 4 &&
                              !strncasecmp(name.ptr(), "uuid", 4);
                     }) &&
         std::any_of(begin, end, [](Item *item) {
           if (item->result_type() != STRING_RESULT || !item->const_item())
             return false;
           StringBuffer<64> buffer;
           const String *text= item->val_str(&buffer);
           if (!text)
             return false;
           const std::string value(text->ptr(), text->length());
           return std::count_if(value.begin(), value.end(), [](unsigned char c) {
                    return std::isxdigit(c);
                  }) != 32 ||
                  value.find_first_not_of("0123456789abcdefABCDEF-") !=
                      std::string::npos;
         });
}

/*
  MONTH('0000-00-00') is 0 and WEEK() NULL. The date is the first day of the year
  0 in DuckDB, which its functions take as any other.
*/
static bool may_have_zero_date(THD *thd, const Field *field)
{
  const TABLE *table= field->table;
  const auto type= field->type();
  if ((type != MYSQL_TYPE_DATE && type != MYSQL_TYPE_DATETIME &&
       type != MYSQL_TYPE_TIMESTAMP) ||
      !table || !table->file || table->file->ht != duckdb_hton)
    return false;
  auto *ctx= myduck::get_thd_context(thd);
  if (ctx->has_buffered_rows())
    return true;
  auto &context= *ctx->get_connection().context;
  bool found= true;
  try
  {
    context.RunFunctionInTransaction([&]() {
      auto &entry= duckdb::Catalog::GetEntry<duckdb::TableCatalogEntry>(
          context, duckdb::QualifiedName(
                       duckdb::Identifier::InvalidCatalog(),
                       duckdb::Identifier(table->s->db.str),
                       duckdb::Identifier(table->s->table_name.str)));
      duckdb::Identifier column(field->field_name.str);
      const auto statistics=
          entry.GetStatistics(context, entry.GetColumnIndex(column).index);
      if (!statistics || !duckdb::NumericStats::HasMinMax(*statistics))
      {
        found= !statistics || statistics->CanHaveNoNull();
        return;
      }
      const auto first= duckdb::NumericStats::Min(*statistics);
      found= type == MYSQL_TYPE_TIMESTAMP
                 ? first.GetValueUnsafe<int64_t>() < 0
                 : first.DefaultCastAs(duckdb::LogicalType::DATE)
                           .GetValueUnsafe<duckdb::date_t>() <
                       duckdb::Date::FromDate(1, 1, 1);
    });
  }
  catch (const std::exception &)
  {
  }
  return found;
}

/* In the columns that the statement reads, also those of derived tables */
static bool reads_zero_date(THD *thd)
{
  for (const TABLE_LIST *tbl= thd->lex->query_tables; tbl; tbl= tbl->next_global)
    if (tbl->table && !tbl->is_view_or_derived())
      for (Field **field= tbl->table->field; *field; field++)
        if (bitmap_is_set(tbl->table->read_set, (*field)->field_index) &&
            may_have_zero_date(thd, *field))
          return true;
  return false;
}

/* All but comparisons and what passes the date on */
static bool calculates_with_date(const Item_func *function)
{
  if (compares_values(function))
    return false;
  for (const char *name : {"year", "ifnull", "coalesce", "if", "case", "nullif",
                           "greatest", "least", "cast_as_date"})
    if (!strcmp(function->func_name(), name))
      return false;
  return std::any_of(
      function->arguments(), function->arguments() + function->argument_count(),
      [](Item *item) {
        /* INTERVAL(a, b, c) has a row, and a row no type */
        if (item->cmp_type() == ROW_RESULT)
          return false;
        const auto type= item->field_type();
        return !item->const_item() &&
               (type == MYSQL_TYPE_DATE || type == MYSQL_TYPE_NEWDATE ||
                type == MYSQL_TYPE_DATETIME || type == MYSQL_TYPE_TIMESTAMP);
      });
}

/* The text of the YEAR 0 is 0000 */
static bool prints_year(THD *thd, Item **begin, Item **end)
{
  return std::any_of(begin, end, [&](Item *item) {
    item= item->real_item();
    if (item->field_type() != MYSQL_TYPE_YEAR)
      return false;
    const Field *field= item->type() == Item::FIELD_ITEM
                            ? static_cast<Item_field *>(item)->field
                            : nullptr;
    return !field || may_have(thd, field, "@ = 0");
  });
}

/*
  MariaDB takes one collation for all parts of (a INTERSECT b) UNION c, and
  compares x with each part in x IN (a EXCEPT b), which is another result only for
  parts of several collations or with ALL
*/
static bool mixes_sets_of_text(SELECT_LEX *first)
{
  SELECT_LEX_UNIT *unit= first->master_unit();
  if (unit->first_select() != first)
    return false;
  uint parts= 0;
  bool has_sets= false, has_text= false, has_others= false, has_all= false;
  std::vector<CHARSET_INFO *> collations(first->item_list.elements);
  for (SELECT_LEX *sl= first; sl; sl= sl->next_select(), parts++)
  {
    has_sets|= parts && (sl->get_linkage() == INTERSECT_TYPE ||
                         sl->get_linkage() == EXCEPT_TYPE);
    has_all|= parts && !sl->distinct;
    List_iterator_fast<Item> items(sl->item_list);
    for (size_t i= 0; Item *item= items++; i++)
    {
      if (i >= collations.size() || item->result_type() != STRING_RESULT ||
          item->cmp_type() != STRING_RESULT)
        continue;
      has_text= true;
      CHARSET_INFO *&known= collations[i];
      has_others|= known && known != item->collation.collation;
      known= item->collation.collation;
    }
  }
  if (!has_sets || !has_text)
    return false;
  const bool is_compared=
      unit->item && unit->item->substype() != Item_subselect::EXISTS_SUBS &&
      unit->item->substype() != Item_subselect::SINGLEROW_SUBS;
  return (is_compared && (has_others || has_all)) || (parts > 2 && has_others);
}

/* DuckDB fills in what the format does not say, MariaDB has a 0 there */
static bool names_whole_date(THD *thd, Item *format)
{
  if (format->real_item()->type() == Item::FIELD_ITEM)
    return !may_have(thd, static_cast<Item_field *>(format->real_item())->field,
                     "contains(@, '%%') OR NOT (regexp_matches(@, '%[Yy]') AND "
                     "regexp_matches(@, '%[mcbM]') AND "
                     "regexp_matches(@, '%[deD]'))");
  StringBuffer<64> buffer;
  const String *text= format->const_item() ? format->val_str(&buffer) : nullptr;
  if (!text)
    return format->const_item();
  bool year= false, month= false, day= false, only_time= true;
  for (size_t i= 0; i + 1 < text->length(); i++)
    if (text->ptr()[i] == '%')
    {
      const char part= text->ptr()[++i];
      year|= part == 'Y' || part == 'y';
      month|= strchr("mcbM", part) != nullptr;
      day|= strchr("deD", part) != nullptr;
      only_time&= strchr("HhIiklprSsTf%", part) != nullptr;
    }
  return only_time || (year && month && day);
}

/* Functions of values for which DuckDB fails or has another result */
static bool takes_unsuitable_value(THD *thd, const Item_func *function)
{
  const char *name= function->func_name();
  auto is= [&](std::initializer_list<const char *> names) {
    return std::any_of(names.begin(), names.end(), [&](const char *other) {
      return !strcmp(name, other);
    });
  };
  Item **begin= function->arguments(), **end= begin + function->argument_count();
  if (function->result_type() == STRING_RESULT && prints_year(thd, begin, end))
    return true;
  auto is_text= [](const Item *item) {
    return item->result_type() == STRING_RESULT &&
           item->cmp_type() == STRING_RESULT;
  };
  if (is({"format_bytes"}))
    return true;
  /* The column of the result has 12 characters for a FLOAT and 22 for a DOUBLE */
  if (function->result_type() == STRING_RESULT && std::any_of(begin, end, [&](Item *item) {
        item= item->real_item();
        if (item->type() != Item::FIELD_ITEM || item->result_type() != REAL_RESULT)
          return false;
        return may_have(thd, static_cast<Item_field *>(item)->field,
                        item->field_type() == MYSQL_TYPE_FLOAT
                            ? "abs(@) >= 1e11 OR (@ <> 0 AND abs(@) < 1e-3)"
                            : "@ <= -1e15 OR (@ <> 0 AND @ BETWEEN -1e-3 AND 1e-4)");
      }))
    return true;
  /* MariaDB says that the number of a character of four bytes is an INT */
  if (is({"ord"}))
    return begin[0]->collation.collation->mbmaxlen > 3 &&
           (begin[0]->real_item()->type() != Item::FIELD_ITEM ||
            may_have(thd, static_cast<Item_field *>(begin[0]->real_item())->field,
                     "unicode(@) > 65535"));
  if (is({"strcmp"}))
    return !std::all_of(begin, end, [&](Item *item) {
      return is_text(item) || item->result_type() == INT_RESULT;
    });
  if (is({"format"}))
    return is_text(begin[0]);
  if (is({"json_quote", "json_normalize", "json_compact",
          "json_loose", "json_detailed"}))
    return !std::all_of(begin, end, is_text);
  if (is({"conv"}))
    return begin[0]->result_type() != INT_RESULT &&
           (begin[0]->result_type() != DECIMAL_RESULT || begin[0]->decimals);
  if (is({"date_format"}))
  {
    if (begin[0]->field_type() == MYSQL_TYPE_TIME)
      return true;
    StringBuffer<64> buffer;
    const String *format=
        begin[1]->const_item() ? begin[1]->val_str(&buffer) : nullptr;
    const std::string_view text=
        format ? std::string_view(format->ptr(), format->length()) : "";
    return text.find("%Z") != std::string_view::npos ||
           text.find("%z") != std::string_view::npos;
  }
  /* 100:00:00 has another hour here than in HOUR() */
  if (is({"extract"}) && begin[0]->field_type() == MYSQL_TYPE_TIME)
  {
    Item *time= begin[0]->real_item();
    if (time->basic_const_item())
      return time->val_int() < 0 || time->val_int() >= 240000;
    return time->type() != Item::FIELD_ITEM ||
           may_have(thd, static_cast<Item_field *>(time)->field,
                    "@ NOT BETWEEN TIME '00:00:00' AND TIME '23:59:59.999999'");
  }
  if (is({"str_to_date"}))
    return !names_whole_date(thd, begin[1]);
  /* 130 is no TINYINT, and 2147483650 no INT */
  if (is({"round"}) && begin[0]->result_type() == INT_RESULT)
  {
    if (!begin[1]->const_item())
      return true;
    const longlong digits= begin[1]->val_int();
    Item *number= begin[0]->real_item();
    return digits < -9 ||
           (digits < 0 &&
            (number->type() != Item::FIELD_ITEM ||
             (number->field_type() == MYSQL_TYPE_LONGLONG
                  ? may_have(thd, static_cast<Item_field *>(number)->field,
                             "@ NOT BETWEEN -1000000000000000000 AND "
                             "1000000000000000000")
                  : number->unsigned_flag ||
                        (number->field_type() != MYSQL_TYPE_INT24 &&
                         (number->field_type() != MYSQL_TYPE_LONG ||
                          may_have(thd, static_cast<Item_field *>(number)->field,
                                   "@ NOT BETWEEN -1000000000 AND "
                                   "1000000000"))))));
  }
  if (is({"%", "mod"}))
    return begin[0]->field_type() == MYSQL_TYPE_FLOAT ||
           begin[1]->field_type() == MYSQL_TYPE_FLOAT;
  /* DuckDB has only whole seconds here */
  if (!is({"unix_timestamp", "time_to_sec"}) || !function->decimals)
    return false;
  Item *time= begin[0]->real_item();
  return time->type() != Item::FIELD_ITEM ||
         may_have(thd, static_cast<Item_field *>(time)->field,
                  is_text(time) ? "contains(@, '.')"
                                : "date_part('microseconds', @) % 1000000 <> 0");
}

static bool query_has_other_functions(THD *thd)
{
  /* NOT a = b is (NOT a) = b then */
  bool found= sorts_distinct_rows_by_others(thd) ||
              ((thd->variables.sql_mode & MODE_HIGH_NOT_PRECEDENCE) &&
               query_mentions(thd, {"not"}));
  found|= query_mentions(thd, {"`current_user`", "\"current_user\"",
                               "`current_role`", "\"current_role\""});
  for (SELECT_LEX *sl : resolved_selects(thd))
    found|= mixes_sets_of_text(sl);
  found|= shows_zerofill(thd);
  bool calculates= false;
  auto visitor= [&](Item *item) {
    if (!found && item->type() == Item::SUM_FUNC_ITEM &&
        (static_cast<Item_sum *>(item)->sum_func() == Item_sum::AVG_FUNC ||
         static_cast<Item_sum *>(item)->sum_func() ==
             Item_sum::AVG_DISTINCT_FUNC))
      found= is_long_quotient(thd, item);
    /* DuckDB has a DOUBLE for it */
    if (item->type() == Item::CONST_ITEM &&
        item->result_type() == DECIMAL_RESULT &&
        item->decimal_int_part() + item->decimals > 38)
      found= true;
    if (item->type() == Item::SUM_FUNC_ITEM)
    {
      auto *sum= static_cast<Item_sum *>(item);
      found|= averages_long_numbers(thd, sum) ||
              (sum->sum_func() == Item_sum::GROUP_CONCAT_FUNC &&
               prints_year(thd, sum->arguments(),
                           sum->arguments() + sum->get_arg_count()));
    }
    if (item->type() == Item::SUM_FUNC_ITEM)
      switch (static_cast<Item_sum *>(item)->sum_func())
      {
      case Item_sum::UDF_SUM_FUNC:
      case Item_sum::SP_AGGREGATE_FUNC:
        found= true;
        break;
      default:
        break;
      }
    if (found || item->type() != Item::FUNC_ITEM)
      return;
    auto *function= static_cast<Item_func *>(item);
    if (function->functype() == Item_func::FUNC_SP ||
        function->functype() == Item_func::UDF_FUNC)
    {
      found= true;
      return;
    }
    Item **arguments= function->arguments();
    const char *name= function->func_name();
    calculates|= calculates_with_date(function);
    if (uses_short_round(function) || negates_bits_first(function) ||
        groups_in_another_way(thd, function) ||
        needs_constants_compared(function) ||
        compares_with_bits(function) || compares_with_no_uuid(function) ||
        takes_unsuitable_value(thd, function))
      found= true;
    else if (const auto *add= dynamic_cast<Item_date_add_interval *>(function))
      found= is_other_interval(add);
    else if (!strcmp(name, "/"))
      found= is_long_quotient(thd, arguments[0]);
    else if (!strcmp(name, "timestampdiff"))
      found= !std::all_of(arguments, arguments + 2, [](Item *time) {
        const auto type= time->field_type();
        return type == MYSQL_TYPE_DATE || type == MYSQL_TYPE_NEWDATE ||
               type == MYSQL_TYPE_DATETIME || type == MYSQL_TYPE_TIMESTAMP ||
               is_plain_datetime_constant(time);
      });
    else if (dynamic_cast<Item_func_case_simple *>(function))
      found= is_json_extract(arguments[0]);
    else if (is_year_comparison(function) || compares_two_collations(function))
      found= true;
    /* Another character set has other bytes */
    else if (!strcmp(name, "cast_as_char") &&
             function->collation.collation == &my_charset_bin)
      found= arguments[0]->result_type() == STRING_RESULT &&
             arguments[0]->cmp_type() == STRING_RESULT &&
             arguments[0]->collation.collation->mbmaxlen < 3 &&
             arguments[0]->collation.collation != &my_charset_bin;
    /* The rewriter of the plan looks for UNSIGNED columns */
    else if (function->argument_count() == 2 &&
             (!strcmp(name, "-") || !strcmp(name, "+") || !strcmp(name, "*")))
    {
      if (arguments[0]->unsigned_flag || arguments[1]->unsigned_flag)
        found= hides_unsigned(arguments[0]) || hides_unsigned(arguments[1]);
      if (name[0] == '*')
        found|= is_long_product(arguments[0], arguments[1]);
      /* DuckDB calculates with BIGINT UNSIGNED as it is */
      if (!strcmp(name, "-") &&
          thd->variables.sql_mode & MODE_NO_UNSIGNED_SUBTRACTION)
        found|= is_unsigned_bigint(arguments[0]) ||
                is_unsigned_bigint(arguments[1]);
    }
    /* The microseconds stay in DuckDB */
    else if (!strcmp(name, "cast_as_datetime") || !strcmp(name, "cast_as_time"))
      found= function->decimals < arguments[0]->decimals &&
             (arguments[0]->const_item()
                  ? has_fraction(arguments[0])
                  : arguments[0]->cmp_type() != STRING_RESULT);
  };
  visit_all_items(thd, visitor);
  return found || (calculates && reads_zero_date(thd));
}

/* CONCAT(1/2) is 0.5000 in MariaDB; DuckDB does not know the digits */
static bool prints_quotient(Item *item)
{
  Item **arguments= nullptr;
  uint count= 0;
  if (item->type() == Item::FUNC_ITEM)
  {
    arguments= static_cast<Item_func *>(item)->arguments();
    count= static_cast<Item_func *>(item)->argument_count();
    for (const char *name : {"dayname", "monthname", "date_format"})
      if (!strcmp(static_cast<Item_func *>(item)->func_name(), name))
        return false;
  }
  else if (item->type() == Item::SUM_FUNC_ITEM)
  {
    arguments= static_cast<Item_sum *>(item)->arguments();
    count= static_cast<Item_sum *>(item)->argument_count();
  }
  return item->result_type() == STRING_RESULT &&
         item->cmp_type() == STRING_RESULT &&
         std::any_of(arguments, arguments + count, has_hidden_digits);
}

/* Makes text of a DOUBLE, which can come from a MEDIAN() in a derived table */
static bool prints_real_number(Item *item)
{
  if (item->result_type() != STRING_RESULT || item->cmp_type() != STRING_RESULT)
    return false;
  auto is_real= [](Item *argument) {
    return argument->result_type() == REAL_RESULT && !argument->const_item();
  };
  if (item->type() == Item::FUNC_ITEM)
  {
    auto *function= static_cast<Item_func *>(item);
    return std::any_of(function->arguments(),
                       function->arguments() + function->argument_count(),
                       is_real);
  }
  if (item->type() != Item::SUM_FUNC_ITEM)
    return false;
  auto *sum= static_cast<Item_sum *>(item);
  return std::any_of(sum->arguments(), sum->arguments() + sum->argument_count(),
                     is_real);
}

/* INSERT INTO t (text) SELECT a/2 */
static bool stores_quotient_as_text(THD *thd)
{
  const TABLE_LIST *target= thd->lex->query_tables;
  if (thd->lex->sql_command != SQLCOM_INSERT_SELECT || !target ||
      !target->table)
    return false;
  List_iterator_fast<Item> columns(thd->lex->field_list);
  List_iterator_fast<Item> values(thd->lex->first_select_lex()->item_list);
  Field **next= target->table->field;
  while (Item *value= values++)
  {
    const Field *field= nullptr;
    if (Item *column= columns++)
    {
      column= column->real_item();
      if (column->type() == Item::FIELD_ITEM)
        field= static_cast<Item_field *>(column)->field;
    }
    else if (!thd->lex->field_list.elements && *next)
      field= *next++;
    if (field &&
        (field->cmp_type() == STRING_RESULT ||
         field->cmp_type() == REAL_RESULT ||
         (field->cmp_type() == DECIMAL_RESULT &&
          field->decimals() > value->decimals)) &&
        !has_known_digits(value) && value->result_type() == DECIMAL_RESULT)
      return true;
  }
  return false;
}

static bool query_prints_quotient(THD *thd)
{
  bool found= stores_quotient_as_text(thd);
  for (SELECT_LEX *sl : resolved_selects(thd))
    found|= unites_quotient_with_text(sl);
  bool has_median= false, prints_real= false;
  auto visitor= [&](Item *item) {
    found= found || prints_quotient(item);
    has_median|= is_median(item);
    prints_real|= prints_real_number(item);
  };
  visit_all_items(thd, visitor);
  return found || (has_median && prints_real);
}

/*
  DuckDB returns the whole text, and compares DISTINCT values joined to one
  text: 1, 11 is not 11, 1
*/
static bool query_has_other_group_concat(THD *thd)
{
  bool found= false;
  auto visitor= [&](Item *item) {
    if (item->type() != Item::SUM_FUNC_ITEM ||
        static_cast<Item_sum *>(item)->sum_func() !=
            Item_sum::GROUP_CONCAT_FUNC)
      return;
    auto *concat= static_cast<Item_func_group_concat *>(item);
    found|= concat->get_distinct() && concat->get_count_field() > 1;
  };
  visit_all_items(thd, visitor);
  return found;
}

static bool is_char_column(Item *item, bool only_nopad= false)
{
  item= item->real_item();
  if (item->type() != Item::FIELD_ITEM)
    return false;
  const Field *field= static_cast<Item_field *>(item)->field;
  return field && field->real_type() == MYSQL_TYPE_STRING &&
         field->charset() != &my_charset_bin &&
         (!only_nopad || field->charset()->state & MY_CS_NOPAD);
}

/* PAD_CHAR_TO_FULL_LENGTH: DuckDB stores a CHAR without its spaces */
static bool query_shows_padding(THD *thd)
{
  if (!(thd->variables.sql_mode & MODE_PAD_CHAR_TO_FULL_LENGTH))
    return false;
  bool found= false;
  for (SELECT_LEX *sl : resolved_selects(thd))
  {
    List_iterator_fast<Item> items(sl->item_list);
    while (Item *item= items++)
      found|= is_char_column(item);
  }
  auto visitor= [&](Item *item) {
    Item **arguments= nullptr;
    uint count= 0;
    bool compares= false;
    if (item->type() == Item::FUNC_ITEM)
    {
      auto *function= static_cast<Item_func *>(item);
      arguments= function->arguments();
      count= function->argument_count();
      compares= compares_values(function);
    }
    else if (item->type() == Item::SUM_FUNC_ITEM)
    {
      arguments= static_cast<Item_sum *>(item)->arguments();
      count= static_cast<Item_sum *>(item)->argument_count();
    }
    for (uint i= 0; i < count; i++)
      found|= is_char_column(arguments[i], compares);
  };
  visit_all_items(thd, visitor);
  return found;
}

/* DuckDB has the English names of days and months */
static bool query_names_days(THD *thd)
{
  if (thd->variables.lc_time_names == &my_locale_en_US)
    return false;
  return query_mentions(
      thd, {"date_format", "from_unixtime", "dayname", "monthname"});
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

static bool has_session_row_limit(THD *thd)
{
  return thd->lex->sql_command == SQLCOM_SELECT &&
         thd->variables.select_limit != HA_POS_ERROR &&
         !thd->lex->unit.global_parameters()->limit_params.explicit_limit;
}

/* SQL_CALC_FOUND_ROWS: DuckDB stops at the limit, and has to count then */
static bool counts_all_rows(THD *thd)
{
  if (!(thd->lex->first_select_lex()->options & OPTION_FOUND_ROWS))
    return false;
  if (has_session_row_limit(thd))
    return true;
  const SELECT_LEX *last= thd->lex->unit.global_parameters();
  return thd->lex->first_select_lex()->limit_params.explicit_limit ||
         (last && last->limit_params.explicit_limit);
}

static bool counts_in_mariadb(THD *thd, bool has_external_tables)
{
  return counts_all_rows(thd) &&
         (has_external_tables || has_session_row_limit(thd) ||
          thd->lex->first_select_lex()->next_select());
}

static myduck::TextCollations read_collations(THD *thd)
{
  myduck::TextCollations collations;
  collations.session= thd->variables.collation_connection;
  collations.checks_unsigned=
      !(thd->variables.sql_mode & MODE_NO_UNSIGNED_SUBTRACTION);
  if (myduck::get_thd_force_no_collation(thd))
    collations.session= collations.session->state & MY_CS_NOPAD
                            ? &my_charset_utf8mb4_nopad_bin
                            : &my_charset_utf8mb4_bin;
  for (TABLE_LIST *tbl= thd->lex->query_tables; tbl; tbl= tbl->next_global)
  {
    if (!tbl->table || tbl->is_view_or_derived() ||
        tbl->table->file->ht != duckdb_hton)
      continue;
    const TABLE_SHARE *share= tbl->table->s;
    for (Field **f= tbl->table->field; *f; f++)
      if ((*f)->has_charset() &&
          bitmap_is_set(tbl->table->read_set, (*f)->field_index))
        collations.columns.push_back(
            {std::string(share->db.str, share->db.length),
             std::string(share->table_name.str, share->table_name.length),
             std::string((*f)->field_name.str, (*f)->field_name.length),
             (*f)->charset()});
  }
  return collations;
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

static bool reads_changing_column(THD *thd, const TABLE *table)
{
  if (!table->vfield)
    return false;
  for (Field **field= table->vfield; *field; field++)
    if (bitmap_is_set(table->read_set, (*field)->field_index) &&
        is_changing_column(thd, *field))
      return true;
  return false;
}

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

    if (reads_changing_column(thd, tbl->table) || reads_long_decimal(tbl->table))
      return false;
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

static char unescape(char c)
{
  switch (c)
  {
  case 'n':
    return '\n';
  case 't':
    return '\t';
  case 'r':
    return '\r';
  case 'b':
    return '\b';
  case '0':
    return 0;
  case 'Z':
    return '\032';
  default:
    return c;
  }
}

/* 'it\'s' and "it's" as DuckDB reads them: 'it''s' */
static void append_standard_string(std::string_view text, bool escapes,
                                   std::string &sql)
{
  const char quote= text[0];
  sql+= '\'';
  for (size_t i= 1; i + 1 < text.size(); i++)
  {
    char c= text[i];
    if (escapes && c == '\\' && i + 2 < text.size())
    {
      c= text[++i];
      /* LIKE needs them */
      if (c == '%' || c == '_')
        sql+= '\\';
      c= unescape(c);
    }
    else if (c == quote)
      i++;
    if (c == '\'')
      sql+= c;
    sql+= c;
  }
  sql+= '\'';
}

/**
  The statement with its strings as in the SQL standard.
  @return false if DuckDB could read it in another way than MariaDB
*/
static bool standard_statement(THD *thd, std::string &sql)
{
  const std::string query(thd->query(), thd->query_length());
  const bool ansi_quotes= thd->variables.sql_mode & MODE_ANSI_QUOTES,
             escapes= thd->backslash_escapes();
  if ((escapes && query.find('\\') != std::string::npos) ||
      (!ansi_quotes && query.find('"') != std::string::npos))
  {
    size_t i= 0;
    while (i < query.size())
    {
      const bool is_string=
          query[i] == '\'' || (query[i] == '"' && !ansi_quotes);
      size_t end;
      switch (myduck::scan_sql_region(query, i, is_string && escapes, end))
      {
      case myduck::SqlRegionType::UNTERMINATED:
        return false;
      case myduck::SqlRegionType::QUOTED:
        if (is_string)
        {
          /* 'a'"b" are two strings, and x"41" is a column with an alias */
          const unsigned char last= sql.empty() ? ' ' : sql.back();
          if (last == '\'' ||
              (query[i] == '"' &&
               (isalnum(last) || last == '_' || last == '$' || last >= 0x80)))
            sql+= ' ';
          append_standard_string(
              std::string_view(query).substr(i, end - i), escapes, sql);
          i= end;
          break;
        }
        [[fallthrough]];
      case myduck::SqlRegionType::COMMENT:
        sql.append(query, i, end - i);
        i= end;
        break;
      default:
        sql+= query[i++];
      }
    }
  }
  else
    sql= query;
  return sql.find('\0') == std::string::npos &&
         !myduck::mariadb_query_has_lexical_mismatch(thd, sql.data(), sql.size(),
                                                     true);
}

static bool extract_source_query(THD *thd, std::string &source)
{
  std::string sql;
  if (!standard_statement(thd, sql))
    return false;
  const bool strip_prefix= thd->lex->sql_command == SQLCOM_INSERT_SELECT;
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
    myduck::SqlRegionType region= myduck::scan_sql_region(sql, i, false, end);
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

bool get_statement_parameters(THD *thd, std::vector<duckdb::Value> &values)
{
  List_iterator_fast<Item_param> parameters(thd->lex->param_list);
  while (Item_param *parameter= parameters++)
  {
    duckdb::Value value;
    if (parameter->has_no_value() ||
        !static_cast<const Item *>(parameter)->is_evaluable_expression())
      return false;
    if (!parameter->is_null() &&
        static_cast<const Item *>(parameter)->cmp_type() == TIME_RESULT)
    {
      StringBuffer<MAX_DATE_STRING_REP_LENGTH> buffer;
      const String *text= parameter->val_str(&buffer);
      if (!text)
        return false;
      const auto kind=
          static_cast<const Item *>(parameter)->type_handler()
              ->mysql_timestamp_type();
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

/* A number as a sort key is a position, and LIMIT NULL returns no rows. */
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
  for (SELECT_LEX *sl : resolved_selects(thd))
    if (is_special(sl))
      return true;
  SELECT_LEX *global= thd->lex->unit.global_parameters();
  return global && is_special(global);
}

static bool bind_parameters(THD *thd, const std::string &query,
                            duckdb::unique_ptr<duckdb::SQLStatement> &statement)
{
  if (!thd->lex->param_list.elements)
    return true;
  std::vector<duckdb::Value> values;
  if (statement || (thd->stmt_arena && thd->stmt_arena->is_stmt_prepare()) ||
      has_parameter_with_special_meaning(thd) ||
      !get_statement_parameters(thd, values))
    return false;
  try
  {
    statement= myduck::parse_mariadb_statement(
        myduck::get_thd_context(thd)->parse_connection(), query);
    return myduck::bind_statement_parameters(
        *statement->Cast<duckdb::SelectStatement>().node, *statement, values);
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
    for (SELECT_LEX *sl : resolved_selects(thd))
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
        ctx->parse_connection(), query,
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

/* Texts, and one GREATEST() in another only once: each copies its arguments */
static bool is_text_item(Item *item)
{
  return item->result_type() == STRING_RESULT &&
         item->cmp_type() == STRING_RESULT;
}

/* An ENUM or SET adds its number, also in IFNULL(enum, 'x') */
static bool reads_enum(Item *item)
{
  bool found= false;
  auto visitor= [&](Item *part) {
    const auto type= part->real_type_handler()->real_field_type();
    found|= type == MYSQL_TYPE_ENUM || type == MYSQL_TYPE_SET ||
            is_enum_column(part);
  };
  visit_item(item, visitor);
  return found;
}

/* Every SUM() and AVG() of the statement adds texts */
static bool sums_only_texts(THD *thd)
{
  bool found= false, others= false;
  auto visitor= [&](Item *item) {
    if (item->type() != Item::SUM_FUNC_ITEM)
      return;
    auto *sum= static_cast<Item_sum *>(item);
    switch (sum->sum_func())
    {
    case Item_sum::SUM_FUNC:
    case Item_sum::SUM_DISTINCT_FUNC:
    case Item_sum::AVG_FUNC:
    case Item_sum::AVG_DISTINCT_FUNC:
      found= true;
      others|= !is_text_item(sum->get_arg(0)) || reads_enum(sum->get_arg(0));
      break;
    default:
      break;
    }
  };
  visit_all_items(thd, visitor);
  return found && !others;
}

/*
  IFNULL(date, ''): the result is a text. True if the statement has such a
  function, and only dates and texts in all that have a text constant.
*/
static bool shows_dates_or_texts(THD *thd)
{
  bool found= false, others= false;
  auto visitor= [&](Item *item) {
    if (item->type() != Item::FUNC_ITEM || !is_text_item(item))
      return;
    auto *function= static_cast<Item_func *>(item);
    std::vector<Item *> results;
    const char *name= function->func_name();
    const uint count= function->argument_count();
    if (!strcmp(name, "ifnull") || !strcmp(name, "coalesce"))
      results.assign(function->arguments(), function->arguments() + count);
    else if (!strcmp(name, "if"))
      results.assign(function->arguments() + 1, function->arguments() + count);
    bool has_constant= false, has_date= false, has_others= false;
    for (Item *result : results)
    {
      const auto type= result->field_type();
      const bool is_date=
          type == MYSQL_TYPE_DATE || type == MYSQL_TYPE_NEWDATE ||
          ((type == MYSQL_TYPE_DATETIME || type == MYSQL_TYPE_TIMESTAMP) &&
           !result->decimals);
      const bool is_text= is_text_item(result);
      has_constant|= is_text && result->const_item();
      has_date|= is_date;
      has_others|= !is_date && !is_text;
    }
    found|= has_constant && has_date;
    others|= has_constant && has_others;
  };
  visit_all_items(thd, visitor);
  return found && !others && !reads_zero_date(thd);
}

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
    others|= function->argument_count() > 4;
    for (uint i= 0; i < function->argument_count(); i++)
    {
      Item *argument= function->arguments()[i]->real_item();
      others|= argument->result_type() != STRING_RESULT ||
               argument->cmp_type() != STRING_RESULT ||
               (is_extreme(argument) &&
                std::any_of(
                    static_cast<Item_func *>(argument)->arguments(),
                    static_cast<Item_func *>(argument)->arguments() +
                        static_cast<Item_func *>(argument)->argument_count(),
                    is_extreme)) ||
               (argument->type() == Item::FIELD_ITEM &&
                static_cast<Item_field *>(argument)->field->real_type() !=
                    MYSQL_TYPE_VARCHAR);
    }
  };
  visit_all_items(thd, visitor);
  return found && !others;
}

static myduck::StatementNames read_names(THD *thd)
{
  myduck::StatementNames names;
  for (SELECT_LEX *sl= thd->lex->first_select_lex(); sl; sl= sl->next_select())
  {
    names.selects.emplace_back();
    List_iterator_fast<Item> items(sl->item_list);
    while (Item *item= items++)
    {
      auto &columns= names.selects.back();
      columns.emplace_back();
      const auto *column= dynamic_cast<const Item_ident *>(item);
      if (column && column->table_name.str && column->field_name.str)
        columns.back()= {
            std::string(column->table_name.str, column->table_name.length),
            std::string(column->field_name.str, column->field_name.length)};
    }
  }
  auto account= [](const char *user, const char *host) {
    return user ? std::make_unique<std::string>(std::string(user) + "@" + host)
                : nullptr;
  };
  const Security_context &login= thd->main_security_ctx;
  const Security_context &current= *thd->security_ctx;
  auto &values= names.session_values;
  values["user"]= account(login.user, login.host_or_ip);
  values["current_user"]= account(current.priv_user, current.priv_host);
#ifdef OLD_MODE_SESSION_USER_IS_USER
  if (!(thd->variables.old_behavior & OLD_MODE_SESSION_USER_IS_USER))
    values["session_user"]= account(login.priv_user, login.priv_host);
  else
#endif
    values["session_user"]= account(login.user, login.host_or_ip);
  values["current_role"]=
      current.priv_role[0] ? std::make_unique<std::string>(current.priv_role)
                           : nullptr;
  values["version"]= std::make_unique<std::string>(server_version);
  names.has_text_extremes= has_text_extremes(thd);
  names.sums_only_texts= sums_only_texts(thd);
  names.shows_dates_or_texts= shows_dates_or_texts(thd);
  return names;
}

static bool reads_rows(THD *thd)
{
  return (!thd->lex->describe || thd->lex->analyze_stmt) &&
         !(thd->stmt_arena && thd->stmt_arena->is_stmt_prepare());
}

static bool
duckdb_can_bind(THD *thd, const std::string &query, bool has_external_tables,
                duckdb::unique_ptr<duckdb::SQLStatement> &statement,
                myduck::EnumColumns &enums, std::string &error,
                myduck::BoundQuery *changed_rows= nullptr)
{
  /* For a statement in the binary log: MariaDB does not see a TIMESTAMP read */
  thd->used|= THD::TIME_ZONE_USED;
  const size_t enum_sort_keys= count_enum_sort_keys(thd);
  enums= read_enum_columns(thd);
  if (has_external_tables)
    register_external_tables(thd);
  bool result= myduck::duckdb_can_bind(
      thd, query, statement, read_names(thd), enums, enum_sort_keys, error,
      changed_rows, has_external_tables);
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

static bool has_invisible_column(THD *thd)
{
  for (const TABLE_LIST *used= thd->lex->query_tables; used;
       used= used->next_global)
    if (used->table && used->table->file &&
        used->table->file->ht == duckdb_hton)
      for (Field **field= used->table->field; *field; field++)
        if ((*field)->invisible == INVISIBLE_USER)
          return true;
  return false;
}

/* Why the items of a statement are not for DuckDB, or nullptr */
static const char *reason_for_mariadb(THD *thd)
{
  if (has_invisible_column(thd))
    return "a table has an INVISIBLE column";
  if (query_has_explicit_system_time(thd))
    return "explicit system-time clause";
  if (thd->variables.sql_mode & (MODE_ORACLE | MODE_EMPTY_STRING_IS_NULL))
    return "sql_mode";
  if (query_has_views(thd))
    return "query references a view";
  if (counts_in_mariadb(thd, false))
    return "SQL_CALC_FOUND_ROWS with a row limit";
  if (query_references_invisible_fields(thd))
    return "query references invisible fields";
  if (query_computes_with_opaque_fields(thd))
    return "DuckDB has INET4, INET6 and BIT columns in another form";
  if (query_prints_quotient(thd))
    return "digits that DuckDB does not know are part of a text";
  if (query_has_other_group_concat(thd))
    return "several DISTINCT values in GROUP_CONCAT";
  if (query_has_other_functions(thd))
    return "a function that DuckDB calculates in another way";
  if (query_names_days(thd))
    return "names of lc_time_names";
  if (query_shows_padding(thd))
    return "PAD_CHAR_TO_FULL_LENGTH and a CHAR column";
  if (query_takes_enum_as_number(thd))
    return "the query compares an ENUM or SET with a number";
  return nullptr;
}

static bool impossible_condition(Item *condition)
{
  if (!condition || !condition->fixed())
    return false;
  if (condition->type() == Item::COND_ITEM &&
      static_cast<Item_cond *>(condition)->functype() == Item_func::COND_AND_FUNC)
  {
    List_iterator_fast<Item> parts(
        *static_cast<Item_cond *>(condition)->argument_list());
    while (Item *part= parts++)
      if (impossible_condition(part))
        return true;
  }
  auto integer= [](Item *item) {
    return item->type() == Item::CONST_ITEM && item->real_item() == item &&
           dynamic_cast<Item_int *>(item);
  };
  if (integer(condition))
    return !condition->val_bool();
  if (condition->type() != Item::FUNC_ITEM)
    return false;
  auto *cmp= static_cast<Item_func *>(condition);
  return cmp->functype() == Item_func::EQ_FUNC && cmp->argument_count() == 2 &&
         integer(cmp->arguments()[0]) && integer(cmp->arguments()[1]) &&
         !cmp->val_bool();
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
    if (thd->lex->sql_command == SQLCOM_SELECT &&
        impossible_condition(sel_lex->where))
      return reject_select_pushdown(thd, "constant false WHERE condition");
    if (has_duckdb_insert_target(thd))
      return reject_select_pushdown(
          thd, "INSERT ... SELECT target is not eligible for pushdown");
    if (has_unsupported_insert_select_clauses(thd))
      return reject_select_pushdown(
          thd, "INSERT ... SELECT clauses are not supported for pushdown");
    if (const char *reason= reason_for_mariadb(thd))
      return reject_select_pushdown(thd, reason);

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
    if (!bind_parameters(thd, query, statement))
      return reject_select_pushdown(thd, "prepared statement parameters");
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
    if (const char *reason= reason_for_mariadb(thd))
      return reject_select_pushdown(thd, reason);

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
    if (!bind_parameters(thd, query, statement))
      return reject_select_pushdown(thd, "prepared statement parameters");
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

/* ----- UPDATE and DELETE ----- */

/* Lets the functions above take the statement for the SELECT of its rows */
class ReadAsSelect
{
public:
  ReadAsSelect(THD *thd, Item *condition, List<Item> &values)
      : m_lex(*thd->lex), m_select(*thd->lex->first_select_lex()),
        m_command(thd->lex->sql_command), m_where(m_select.where),
        m_values(values)
  {
    m_lex.sql_command= SQLCOM_SELECT;
    m_select.where= condition;
    m_select.item_list.swap(m_values);
  }
  ~ReadAsSelect()
  {
    m_select.item_list.swap(m_values);
    m_select.where= m_where;
    m_lex.sql_command= m_command;
  }
  ReadAsSelect(const ReadAsSelect &)= delete;

private:
  LEX &m_lex;
  SELECT_LEX &m_select;
  const enum_sql_command m_command;
  COND *const m_where;
  List<Item> &m_values;
};

/* Nobody would hear of the warning, and a strict sql_mode has an error */
static bool may_warn(const Item_func *function)
{
  const char *name= function->func_name();
  auto is= [&](std::initializer_list<const char *> names) {
    return std::any_of(names.begin(), names.end(), [&](const char *other) {
      return !strcasecmp(name, other);
    });
  };
  if (!function->argument_count())
    return false;
  /* In a condition DuckDB does not notice that it is out of range */
  if (is({"+", "-", "*"}) && function->unsigned_flag &&
      function->result_type() == INT_RESULT)
    return true;
  Item *value= function->arguments()[0]->real_item();
  if (is({"cast_as_char"}))
    return value->max_char_length() > function->max_char_length() ||
           value->result_type() == REAL_RESULT;
  /* MariaDB has -0.0 for MOD(-5, 2.5), which is not equal to 0 */
  if (is({"%", "mod"}) && function->result_type() == DECIMAL_RESULT)
    return true;
  if (is({"cast_as_signed"}))
    return value->result_type() != INT_RESULT ||
           (value->unsigned_flag &&
            value->max_length > MY_INT64_NUM_DECIMAL_DIGITS - 3);
  if (is({"cast_as_unsigned"}))
    return value->result_type() != INT_RESULT || !value->unsigned_flag;
  if (is({"decimal_typecast"}))
    return (value->result_type() != INT_RESULT &&
            value->result_type() != DECIMAL_RESULT) ||
           value->decimal_int_part() > function->decimal_int_part();
  return is({"float_typecast", "convert", "char", "from_days", "sec_to_time",
             "maketime", "makedate", "addtime", "subtime", "timediff",
             "get_lock", "release_lock", "sleep", "benchmark", "nextval",
             "lastval", "setval", "last_insert_id", "row_count", "found_rows",
             "master_pos_wait", "uuid_short", "json_valid"});
}

/* FLOAT(M,D) is compared with a tolerance */
static bool is_fixed_float(Item *item)
{
  return item->type() == Item::FIELD_ITEM &&
         item->result_type() == REAL_RESULT && item->decimals < NOT_FIXED_DEC;
}

/* What an UPDATE or DELETE has to have in addition to a SELECT */
static bool can_find_rows(THD *thd, const TABLE *table)
{
  for (SELECT_LEX *sl= thd->lex->all_selects_list; sl;
       sl= sl->next_select_in_list())
    if (sl->uncacheable & (UNCACHEABLE_SIDEEFFECT | UNCACHEABLE_RAND))
      return false;
  uint own= 0;
  for (const TABLE_LIST *used= thd->lex->query_tables; used;
       used= used->next_global)
  {
    if (used->prelocking_placeholder)
      continue;
    if (!used->table || used->is_view_or_derived() ||
        used->table->file->ht != duckdb_hton)
      return false;
    own+= used->table->s == table->s;
  }
  if (own != 1)
    return false;
  bool found= false;
  auto visitor= [&](Item *item) {
    found|= (item->type() == Item::FUNC_ITEM &&
             may_warn(static_cast<Item_func *>(item))) ||
            (item->used_tables() & RAND_TABLE_BIT) || is_fixed_float(item);
  };
  visit_all_items(thd, visitor);
  return !found;
}

/* A value with more digits than DuckDB shows of it is stored in another way */
static bool shows_all_digits(List<Item> &values)
{
  List_iterator_fast<Item> items(values);
  while (Item *value= items++)
    if (value->result_type() == DECIMAL_RESULT && has_hidden_digits(value))
      return false;
  return true;
}

/** @return why MariaDB has to run the statement, or an empty text */
static std::string make_dml_query(THD *thd, const TABLE *table, Item *condition,
                                  List<Item> &values,
                                  const std::vector<bool> &is_asked,
                                  DmlQuery &query)
{
  if (!shows_all_digits(values))
    return "a new value with more digits than it shows";
  const ReadAsSelect as_select(thd, condition, values);
  try
  {
    if (const char *reason= reason_for_mariadb(thd))
      return reason;
    if (!can_find_rows(thd, table) || reads_changing_column(thd, table) ||
        reads_long_decimal(table))
      return "a value, function or table that only a SELECT can have";
    std::string text;
    if (!standard_statement(thd, text))
      return "the source is not eligible";
    auto change= myduck::parse_mariadb_change(
        myduck::get_thd_context(thd)->parse_connection(), text);
    auto statement= myduck::rows_to_change(*change);
    std::vector<duckdb::Value> parameters;
    if (thd->lex->param_list.elements &&
        (!get_statement_parameters(thd, parameters) ||
         !myduck::bind_statement_parameters(*statement->node, *statement,
                                            parameters)))
      return "prepared statement parameters";
    auto &list= statement->node->Cast<duckdb::SelectNode>().select_list;
    if (!is_asked.empty() && list.size() != is_asked.size())
      return "another number of values";
    duckdb::vector<duckdb::unique_ptr<duckdb::ParsedExpression>> asked;
    for (size_t i= 0; i < is_asked.size(); i++)
      if (is_asked[i])
      {
        asked.push_back(std::move(list[i]));
        asked.back()->SetAlias(
            duckdb::Identifier(myduck::dml_value_name(i)));
      }
    if (!asked.empty())
      list= std::move(asked);
    else
      statement= duckdb::unique_ptr_cast<duckdb::SQLStatement,
                                         duckdb::SelectStatement>(
          myduck::ChangeOfRows(*statement).row_ids());
    duckdb::unique_ptr<duckdb::SQLStatement> checked= std::move(statement);
    std::string error;
    if (!duckdb_can_bind(thd, text, false, checked, query.enums, error,
                         &query.bound))
      return error;
    query.rows= std::make_unique<myduck::ChangeOfRows>(
        checked->Cast<duckdb::SelectStatement>());
    return {};
  }
  catch (const std::exception &e)
  {
    return duckdb::ErrorData(e).Message();
  }
}

bool prepare_dml_query(THD *thd, const TABLE *table, Item *condition,
                       List<Item> &values, const std::vector<bool> &is_asked,
                       DmlQuery &query)
{
  const std::string reason=
      make_dml_query(thd, table, condition, values, is_asked, query);
  if (!reason.empty() && myduck::duckdb_log_options & LOG_DUCKDB_QUERY)
    sql_print_information("DuckDB: MariaDB looks for the rows to change (%s)",
                          reason.c_str());
  return !reason.empty();
}

static duckdb::unique_ptr<duckdb::DataChunk>
fetch_chunk(myduck::DuckdbChunkStream &stream, bool writing= false)
{
  using State= duckdb::QueryResultState;
  State state;
  while (!duckdb::IsObservable(state= stream.ExecuteTask()))
  {
    if (state == State::BLOCKED || (writing && state == State::NO_TASKS_AVAILABLE))
      stream.WaitForTask();
    else if (state == State::NO_TASKS_AVAILABLE)
      std::this_thread::yield();
  }
  return state == State::EXECUTION_ERROR ? nullptr : stream.Fetch();
}

bool run_dml_statement(
    THD *thd, const DmlQuery &query,
    duckdb::unique_ptr<duckdb::SQLStatement> statement,
    const std::function<void(duckdb::DataChunk &)> &use_chunk,
    bool &has_warnings, std::string &error)
{
  auto *ctx= myduck::get_thd_context(thd);
  if (ctx->flush_appenders(error))
    return true;
  auto &context= *ctx->get_connection().context;
  myduck::take_noted_warning(context);
  {
    const myduck::SortedEnums sorted(query.enums);
    const myduck::TextCollations collations= read_collations(thd);
    const myduck::UsedCollations used(collations);
    myduck::use_decimals(*statement, query.bound.decimals);
    const std::string text=
        myduck::duckdb_log_options & LOG_DUCKDB_QUERY ? statement->ToString() : "";
    auto stream= myduck::duckdb_stream_mariadb_query(thd, text, error, true,
                                                     std::move(statement));
    try
    {
      while (auto chunk= stream ? fetch_chunk(*stream, true) : nullptr)
        use_chunk(*chunk);
      if (stream && stream->HasError())
        error= stream->GetError();
    }
    catch (const std::exception &e)
    {
      error= duckdb::ErrorData(e).Message();
    }
  }
  ctx->end_interruptible();
  has_warnings= myduck::take_noted_warning(context);
  return !error.empty();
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
  static const std::string weights= "mariadb_text_key(";
  std::string values;
  size_t begin= 0;
  while (true)
  {
    const size_t value= key.find(": ", begin);
    if (value == std::string::npos)
      return key.find("\\x") == std::string::npos ? key : "<text>";
    const size_t end= key.find(", ", value);
    const std::string name= key.substr(begin, value - begin);
    /* Of a text key the error has the sort key only */
    if (duckdb::StringUtil::StartsWith(name, weights))
      values+= "<" +
               name.substr(weights.size(),
                           name.rfind(", ") - weights.size()) +
               ">";
    else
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

bool is_duplicate_key_error(const std::string &error)
{
  const std::string text= error_of_duckdb(error);
  return is_constraint_error(text) &&
         duckdb::StringUtil::EndsWith(phrase_of_error(text),
                                      "uplicate key \"");
}

void report_duckdb_error(THD *thd, const std::string &error, int number)
{
  using duckdb::StringUtil;
  static const std::string foreign_key=
      "foreign key constraint because key \"";
  const std::string text= error_of_duckdb(error);
  const std::string type= text.substr(0, text.find(':'));
  const size_t quote= text.find('"');
  const std::string phrase= phrase_of_error(text);
  const bool is_conflict= type == "TransactionContext Error",
             is_number= StringUtil::StartsWith(text, type + ": Type ") &&
                        (type == "Invalid Input Error" ||
                         type == "Conversion Error");
  if (thd->killed)
    thd->send_kill_message();
  else if (is_duplicate_key_error(error) &&
           myduck::get_thd_context(thd)->lost_race_for_key())
  {
    thd->mark_transaction_to_rollback(true);
    my_printf_error(ER_LOCK_DEADLOCK,
                    "%s: another transaction has inserted it; try restarting "
                    "transaction",
                    MYF(0), text.c_str());
  }
  else if (is_duplicate_key_error(error))
  {
    const std::string values= values_of_key(
        text.substr(phrase.size(), text.rfind('"') - phrase.size()));
    my_printf_error(ER_DUP_ENTRY, ER_THD(thd, ER_DUP_ENTRY_WITH_KEY_NAME),
                    MYF(0), values.c_str(), "PRIMARY");
  }
  else if (is_constraint_error(text) &&
           StringUtil::EndsWith(phrase, foreign_key))
    my_error(StringUtil::Contains(text.substr(text.rfind('"')),
                                  "does not exist")
                 ? ER_NO_REFERENCED_ROW_2
                 : ER_ROW_IS_REFERENCED_2,
             MYF(0),
             text.substr(quote, text.rfind('"') - quote + 1).c_str());
  else if (type == "Invalid Input Error" &&
           StringUtil::EndsWith(text, MARIADB_DIVISION_BY_ZERO))
    my_error(ER_DIVISION_BY_ZERO, MYF(0));
  else if (type == "Invalid Input Error" &&
           StringUtil::EndsWith(text, MARIADB_DATE_OVERFLOW))
    my_error(ER_DATETIME_FUNCTION_OVERFLOW, MYF(0), "datetime");
  else if (type == "Out of Range Error" ||
           type == "Parameter Not Allowed Error" ||
           (is_number && StringUtil::Contains(text, "is out of range for")))
    my_printf_error(ER_DATA_OUT_OF_RANGE, "%s", MYF(0),
                    text.substr(type.size() + 2).c_str());
  else if (is_conflict && StringUtil::Contains(text, "onflict"))
  {
    myduck::get_thd_context(thd)->note_conflict();
    /* DuckDB has ended the transaction, as InnoDB does after a deadlock */
    thd->mark_transaction_to_rollback(true);
    my_printf_error(ER_LOCK_DEADLOCK, "%s; try restarting transaction", MYF(0),
                    text.c_str());
  }
  else
    my_error(ER_GET_ERRMSG, MYF(0), number, error.c_str(), "DuckDB");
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

duckdb::unique_ptr<myduck::DuckdbChunkStream>
ha_duckdb_select_handler::open_stream(
    std::string &error, duckdb::unique_ptr<duckdb::SQLStatement> statement)
{
  const std::string sql(query_string.ptr(), query_string.length());
  const myduck::SortedEnums sorted(enums);
  const myduck::TextCollations collations= read_collations(thd);
  const myduck::UsedCollations used(collations);
  if (has_cross_engine && myduck::read_external_tables(thd, error))
    return nullptr;
  return myduck::duckdb_stream_mariadb_query(thd, sql, error, true,
                                             std::move(statement));
}

/*
  FOUND_ROWS(): LIMIT 5 OFFSET 100 of 7 rows finds 7. With SQL_CALC_FOUND_ROWS
  the rows after the limit count, too.
*/
bool ha_duckdb_select_handler::count_found_rows()
{
  const auto &limit= thd->lex->unit.global_parameters()->limit_params;
  const ha_rows offset= limit.offset_limit ? limit.offset_limit->val_uint() : 0;
  const ha_rows most=
      limit.select_limit ? limit.select_limit->val_uint() : HA_POS_ERROR;
  const bool is_known= counts_all_rows(thd)
                           ? returned_rows && returned_rows < most
                           : returned_rows || !offset || !most;
  thd->limit_found_rows= returned_rows ? offset + returned_rows : 0;
  if (is_known || !count_statement || thd->is_error() || thd->killed)
    return false;
  std::string error;
  auto stream= open_stream(error, std::move(count_statement));
  try
  {
    const auto chunk= stream ? fetch_chunk(*stream) : nullptr;
    if (chunk && chunk->size())
    {
      thd->limit_found_rows= chunk->GetValue(0, 0).GetValue<uint64_t>();
      return false;
    }
    if (stream)
      error= stream->GetError();
  }
  catch (const std::exception &e)
  {
    error= duckdb::ErrorData(e).Message();
  }
  report_duckdb_error(thd, error);
  return true;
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

  interruptible_ctx= myduck::get_thd_context(thd);
  myduck::take_recursion_limit_reached(
      *interruptible_ctx->get_connection().context);

  std::string error;
  if (user_variable_statement &&
      (counts_all_rows(thd) ||
       thd->lex->unit.global_parameters()->limit_params.offset_limit))
    count_statement= myduck::count_without_limit(*user_variable_statement);
  query_stream= open_stream(error, std::move(user_variable_statement));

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
  returned_rows= 0;

  DBUG_RETURN(0);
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
        current_chunk= fetch_chunk(*query_stream);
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

    current_chunk->Flatten();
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
      store_duckdb_vector_in_mysql_format(table->field[col_idx],
                                          current_chunk->data[col_idx],
                                          current_row_index, thd);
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

  current_chunk.reset();
  query_stream.reset();
  const bool failed= count_found_rows();
  if (myduck::take_recursion_limit_reached(
          *myduck::get_thd_context(thd)->get_connection().context))
    push_warning_printf(
        thd, Sql_condition::WARN_LEVEL_WARN, ER_QUERY_RESULT_INCOMPLETE,
        ER_THD(thd, ER_QUERY_RESULT_INCOMPLETE), "max_recursive_iterations =",
        (ulonglong) thd->variables.max_recursive_iterations);
  if (has_cross_engine)
    myduck::clear_external_tables();
  current_row_index= 0;
  end_interruptible();

  free_tmp_table(thd, table);
  table= 0;

  DBUG_RETURN(failed ? HA_ERR_INTERNAL_ERROR : 0);
}
