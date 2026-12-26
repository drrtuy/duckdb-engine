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

#pragma once

#include "duckdb_savepoints.h"
#include <algorithm>
#include <map>
#include <string>
#include <vector>
#include "duckdb_manager.h"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/main/appender.hpp"
#include "field.h"

/** An Appender whose last rows can be taken back while they are buffered */
class UndoableAppender : public duckdb::Appender
{
public:
  using duckdb::Appender::Appender;

  duckdb::idx_t buffered_rows() const
  {
    return collection->Count() + chunk.size();
  }

  /** How often rows went to the table */
  uint64_t flushes() const { return m_flushes; }

  void keep_first(duckdb::idx_t rows);

protected:
  void FlushInternal(duckdb::ColumnDataCollection &rows) override
  {
    m_flushes++;
    duckdb::Appender::FlushInternal(rows);
  }

private:
  uint64_t m_flushes= 0;
};

/** What MariaDB orders and compares a column of a primary key by, as SQL */
std::string key_order(const Field *field);

class DeltaAppender
{
public:
  int append_row_insert(TABLE *table, longlong row_id,
                        const MY_BITMAP *blob_type_map,
                        bool replaces_old= false);

  int append_row_update(TABLE *table, longlong row_id, const uchar *old_row);

  int append_row_delete(TABLE *table, longlong row_id,
                        const uchar *old_row= nullptr);

  static std::string buf_table_name(std::string db, std::string tb)
  {
    return db + "_rds_buf_" + tb;
  }

  DeltaAppender(std::shared_ptr<duckdb::Connection> con, std::string db,
                std::string tb, bool use_tmp_table, bool in_order)
      : m_use_tmp_table(use_tmp_table), m_in_order(in_order),
        m_schema_name(db), m_table_name(tb), m_con(con)
  {
  }

  bool Initialize(TABLE *table);

  int append_mysql_field(const Field *field,
                         const MY_BITMAP *blob_type_map= nullptr);

  DeltaAppender()= default;

  ~DeltaAppender() { cleanup(); }

  bool flush(bool idempotent_flag, myduck::Savepoints &savepoints);

  /** The rows from here on belong to a new statement */
  void start_statement()
  {
    m_earlier_rows= m_appender->buffered_rows();
    m_earlier_flushes= m_appender->flushes();
    m_earlier_row_no= m_row_count;
  }

  bool has_earlier_rows() const { return m_earlier_row_no > 0; }
  bool has_statement_rows() const { return m_row_count > m_earlier_row_no; }

  /** @return true if rows of the statement are in the table already */
  bool undo_statement();

  /** DuckDB error of the last failed flush(), e.g. a constraint violation. */
  const std::string &last_error() const { return m_last_error; }

  void discard();

  void cleanup();

private:
  void generateQuery(std::stringstream &ss, bool delete_flag);

  bool takes_key_too_early();
  bool takes_known_key();

  bool m_use_tmp_table;
  /**
    The rows are images of row events, valid one after another: the last one of
    a key wins. Otherwise they come from one statement, whose old keys are all
    gone before its new rows are there.
  */
  bool m_in_order{true};

  std::string m_last_error;

  std::string m_schema_name;
  std::string m_table_name;
  std::string m_tmp_table_name;

  MY_BITMAP m_pk_bitmap{};
  /* Whether a column is a BLOB, once a row has needed it */
  std::vector<signed char> m_is_blob;
  std::string m_pk_list{""};
  std::vector<std::string> m_pk_names;
  std::vector<myduck::KeyColumn> m_pk_columns;
  /** What MariaDB compares, see KeyRule */
  std::string m_pk_values;
  std::string m_col_list{""};

  uint64_t m_row_count{0};
  bool m_stage{false};
  uint64_t m_stage_generation{0};
  bool m_has_insert{false};
  bool m_has_update{false};
  bool m_has_delete{false};
  bool m_changes_keys{false};
  /** UPDATE ... ORDER BY: the rows change in this order */
  bool m_has_order{false};
  /** Old rows are found by their DuckDB row id, not by the primary key */
  bool m_by_row_id{false};

  std::shared_ptr<duckdb::Connection> m_con;

  uint64_t m_earlier_rows{0};
  uint64_t m_earlier_flushes{0};
  uint64_t m_earlier_row_no{0};

  std::unique_ptr<UndoableAppender> m_appender;
};

class DeltaAppenders
{
public:
  DeltaAppenders(std::shared_ptr<duckdb::Connection> con,
                 myduck::Savepoints &savepoints)
      : m_con(con), m_savepoints(savepoints), m_append_infos()
  {
  }

  ~DeltaAppenders()= default;

  void delete_appender(std::string &db, std::string &tb);

  bool flush_all(bool idempotent_flag, std::string &error_msg);

  void discard_all();

  void start_statement()
  {
    for (auto &info : m_append_infos)
      info.second->start_statement();
  }

  bool has_statement_rows() const
  {
    return std::any_of(m_append_infos.begin(), m_append_infos.end(),
                       [](const auto &info) {
                         return info.second->has_statement_rows();
                       });
  }

  /** @return true if rows of the statement are in a table already */
  bool undo_statement();

  bool is_empty() const { return m_append_infos.empty(); }

  DeltaAppender *get_appender(std::string &db, std::string &tb,
                              bool insert_only, bool in_order, TABLE *table);

private:
  std::shared_ptr<duckdb::Connection> m_con;
  myduck::Savepoints &m_savepoints;

  std::map<std::pair<std::string, std::string>, std::unique_ptr<DeltaAppender>>
      m_append_infos;
};
