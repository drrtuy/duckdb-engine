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

#pragma once

#include "duckdb_plan_columns.h"

#include "duckdb/common/unique_ptr.hpp"

#include <functional>
#include <string>
#include <vector>

struct charset_info_st;

namespace duckdb
{
class ClientContext;
class DatabaseInstance;
class Expression;
}

namespace myduck
{

/* A text column that a query reads, by its names in DuckDB */
struct TextColumn
{
  std::string schema;
  std::string table;
  std::string column;
  const charset_info_st *collation;
};

struct TextCollations
{
  std::vector<TextColumn> columns;
  /* Of literals and of functions that take no text */
  const charset_info_st *session= nullptr;
  /* A difference with an UNSIGNED number may not be negative */
  bool checks_unsigned= true;
};

/* Queries that this thread plans meanwhile compare text as MariaDB does */
class UsedCollations
{
public:
  explicit UsedCollations(const TextCollations &collations);
  ~UsedCollations();
  UsedCollations(const UsedCollations &)= delete;
  UsedCollations &operator=(const UsedCollations &)= delete;
};

const TextCollations *used_collations();

/* While DuckDB binds a query, up to its plan */
void keep_text_constants(bool keep);
bool text_constants_are_kept();

struct KeepTextConstants
{
  KeepTextConstants() { keep_text_constants(used_collations()); }
  ~KeepTextConstants() { keep_text_constants(false); }
};

/**
  Finds the collation that MariaDB gives an expression of a plan. DuckDB only
  knows if a collation tells case and accents apart.
*/
struct TextOrder
{
  const charset_info_st *collation= nullptr;
  /* CAST(x AS CHAR): the collation of a column next to it counts */
  bool is_weak= false;
};

class PlanCollations : public PlanColumns<TextOrder>
{
public:
  PlanCollations(const TextCollations &collations,
                 duckdb::LogicalOperator &plan)
      : PlanColumns(plan), m_collations(collations)
  {
  }

  /* The one of a comparison, where a binary collation wins */
  const charset_info_st *
  common(const std::vector<const duckdb::Expression *> &operands,
         const duckdb::LogicalOperator &op) const;

private:
  TextOrder find(const duckdb::Expression &expression,
                 const duckdb::LogicalOperator &op) const override;
  TextOrder of_table(const duckdb::LogicalGet &get,
                     size_t index) const override;
  TextOrder merge(TextOrder a, TextOrder b) const override;

  const TextCollations &m_collations;
};

/* The text itself, without the functions that DuckDB compares it by */
const duckdb::Expression &collated_text(const duckdb::Expression &expression);

/* What to compare instead of the text, or nullptr if that is the text itself */
duckdb::unique_ptr<duckdb::Expression>
collation_key(duckdb::ClientContext &context, const duckdb::Expression &text,
              const charset_info_st *collation);

/* The same for = only, which is shorter and does not sort as the text */
duckdb::unique_ptr<duckdb::Expression>
equal_key(duckdb::ClientContext &context, const duckdb::Expression &text,
          const charset_info_st *collation);

/* The same for the unique index of a key, see pk_index_exprs() */
duckdb::unique_ptr<duckdb::Expression>
text_key(duckdb::ClientContext &context, const duckdb::Expression &text,
         const charset_info_st *collation);

/* Of utf8 text: the same bytes for all texts that are one key */
std::string weights_of_text(const charset_info_st *collation, const char *text,
                            size_t length);

/* The functions of a query that depend on the collation: LIKE and LOCATE() */
duckdb::unique_ptr<duckdb::Expression>
collated_function(duckdb::ClientContext &context,
                  const duckdb::Expression &function,
                  const charset_info_st *collation);
bool is_collated_function(const duckdb::Expression &expression);

/*
  Functions of text (MARIADB_LOWER and MARIADB_UPPER get their collation from
  collated_case()). SUBSTR(text, from, length) of a position that a text does
  not have is empty in MariaDB, and so is a part of negative length.
*/
#define MARIADB_SUBSTR "mariadb_substr"
#define MARIADB_RIGHT "mariadb_right"

duckdb::unique_ptr<duckdb::Expression>
collated_case(duckdb::ClientContext &context, const duckdb::Expression &function,
              const charset_info_st *collation);

/* A _bin collation of utf8: the bytes of DuckDB's text sort as it says */
bool compares_bytes(const charset_info_st *collation);

/** Whether the text of DuckDB has the character set of this collation */
bool is_utf8(const charset_info_st *collation);

/* Whether the collation tells all ASCII characters but the case apart */
bool compares_ascii_by_case(const charset_info_st *collation);

void register_mariadb_collation_functions(duckdb::DatabaseInstance &db);

} // namespace myduck
