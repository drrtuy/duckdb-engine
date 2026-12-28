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

#include <algorithm>
#include <map>
#include <set>
#include <unordered_set>
#include <vector>
#include <string>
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

class KeySet
{
public:
  bool count(longlong key) const
  {
    if (key == EMPTY)
      return m_has_empty;
    return !m_slots.empty() && m_slots[place(key)] == key;
  }

  void insert(longlong key)
  {
    if (key == EMPTY)
    {
      m_has_empty= true;
      return;
    }
    if (m_slots.size() < (m_size + 1) * 2)
      grow();
    longlong &slot= m_slots[place(key)];
    m_size+= slot != key;
    slot= key;
  }

private:
  static constexpr longlong EMPTY= LLONG_MIN;

  size_t place(longlong key) const
  {
    const size_t mask= m_slots.size() - 1;
    ulonglong hash= (ulonglong) key;
    hash= (hash ^ (hash >> 30)) * 0xBF58476D1CE4E5B9ULL;
    hash= (hash ^ (hash >> 27)) * 0x94D049BB133111EBULL;
    size_t at= (size_t) (hash ^ (hash >> 31)) & mask;
    while (m_slots[at] != EMPTY && m_slots[at] != key)
      at= (at + 1) & mask;
    return at;
  }

  void grow()
  {
    std::vector<longlong> old(std::max<size_t>(m_slots.size() * 2, 16), EMPTY);
    old.swap(m_slots);
    for (longlong key : old)
      if (key != EMPTY)
        m_slots[place(key)]= key;
  }

  std::vector<longlong> m_slots;
  size_t m_size{0};
  bool m_has_empty{false};
};

class DeltaAppender
{
public:
  int append_row_insert(TABLE *table, ulonglong trx_no,
                        const MY_BITMAP *blob_type_map,
                        bool replaces_old= false);

  int append_row_replace(TABLE *table, ulonglong trx_no,
                         const MY_BITMAP *blob_type_map);

  int append_row_update(TABLE *table, ulonglong trx_no, const uchar *old_row,
                        bool row_image= true);

  int append_row_delete(TABLE *table, ulonglong trx_no,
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

  bool flush(bool idempotent_flag);

  bool has_order(bool in_order) const
  {
    return m_use_tmp_table && m_in_order == in_order;
  }

  bool replaces_stored_rows() const { return m_has_update || m_has_delete; }

  void allow_replace() { m_has_delete= true; }

  bool hides_duplicates() const
  {
    return m_use_tmp_table && m_adds_rows && replaces_stored_rows();
  }

  /** The rows from here on belong to a new statement */
  void start_statement()
  {
    m_taken_keys.clear();
    m_earlier_rows= m_appender->buffered_rows();
    m_earlier_flushes= m_appender->flushes();
    m_earlier_row_no= m_row_count;
  }

  bool knows_all_keys() const { return m_row_count == m_known_rows; }
  bool holds_key(longlong key) const { return m_known_keys.count(key) > 0; }
  void record_keys(uint field_index) { m_key_field= (int) field_index; }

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
  void note_key(TABLE *table)
  {
    if (m_key_field < 0)
      return;
    m_known_keys.insert(table->field[m_key_field]->val_int());
    m_known_rows++;
  }

  std::string key_weights(TABLE *table, const uchar *row) const;
  bool refuses_update(TABLE *table, const uchar *old_row, bool key_changed);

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
  std::string m_pk_list{""};
  std::unordered_set<size_t> m_taken_keys;
  int m_unique_index{-1};
  bool m_replaced{false};
  std::string m_col_list{""};

  uint64_t m_row_count{0};
  KeySet m_known_keys;
  uint64_t m_known_rows{0};
  int m_key_field{-1};
  bool m_stage{false};
  uint64_t m_stage_generation{0};
  bool m_has_insert{false};
  bool m_has_update{false};
  bool m_has_delete{false};
  bool m_adds_rows{false};

  std::shared_ptr<duckdb::Connection> m_con;

  uint64_t m_earlier_rows{0};
  uint64_t m_earlier_flushes{0};
  uint64_t m_earlier_row_no{0};

  std::unique_ptr<UndoableAppender> m_appender;
};

class DeltaAppenders
{
public:
  DeltaAppenders(std::shared_ptr<duckdb::Connection> con)
      : m_con(con), m_append_infos()
  {
  }

  ~DeltaAppenders()= default;

  void delete_appender(std::string &db, std::string &tb);

  bool flush_one(const std::string &db, const std::string &tb,
                 std::string &error_msg);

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

  bool has(const std::string &db, const std::string &tb) const
  {
    return m_append_infos.count(std::make_pair(db, tb)) > 0;
  }

  void record_keys(const std::string &db, const std::string &tb)
  {
    m_keyed_tables.insert(std::make_pair(db, tb));
  }
  void forget_keyed_tables() { m_keyed_tables.clear(); }

  static constexpr ulonglong NO_TABLE= ~0ULL;

  DeltaAppender *last_of(ulonglong table_map_id) const
  {
    return table_map_id == m_last_table && table_map_id != NO_TABLE ? m_last
                                                                    : nullptr;
  }
  void remember(ulonglong table_map_id, DeltaAppender *appender)
  {
    m_last_table= table_map_id;
    m_last= appender;
  }
  void forget() { m_last_table= NO_TABLE; }

  DeltaAppender *find(const std::string &db, const std::string &tb) const
  {
    auto it= m_append_infos.find(std::make_pair(db, tb));
    return it == m_append_infos.end() ? nullptr : it->second.get();
  }

  bool has_order(bool in_order) const
  {
    return m_orders[in_order];
  }

  bool replaces_stored_rows(const std::string &db, const std::string &tb) const
  {
    auto it= m_append_infos.find(std::make_pair(db, tb));
    return it != m_append_infos.end() && it->second->replaces_stored_rows();
  }

  bool has_order(const std::string &db, const std::string &tb,
                 bool in_order) const
  {
    auto it= m_append_infos.find(std::make_pair(db, tb));
    return it != m_append_infos.end() && it->second->has_order(in_order);
  }

  DeltaAppender *get_appender(std::string &db, std::string &tb,
                              bool insert_only, bool in_order, TABLE *table);

private:
  std::set<std::pair<std::string, std::string>> m_keyed_tables;
  ulonglong m_last_table{NO_TABLE};
  DeltaAppender *m_last{nullptr};
  std::shared_ptr<duckdb::Connection> m_con;

  std::map<std::pair<std::string, std::string>, std::unique_ptr<DeltaAppender>>
      m_append_infos;
  bool m_orders[2]{false, false};
};
