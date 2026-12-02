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

#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#include "duckdb_manager.h"
#include "field.h"

bool duckdb_local_row_boundary(duckdb::Connection &con,
                               const std::string &schema,
                               const std::string &table, int64_t &boundary,
                               std::string &error);

namespace duckdb
{
class ColumnDataCollection;
class DataChunk;
}

struct ApplyCfg
{
  std::string schema;
  std::string table;
  std::string def_version;
  std::string tmp_table;
  std::string pk_list;
  std::string col_list;
  std::string lit_pk_name;
  int lit_pk_field{-1};
  bool use_tmp_table{false};
  bool direct{false};
  mutable std::mutex pool_mtx;
  mutable std::vector<std::unique_ptr<duckdb::DataChunk>> pool;
  std::unique_ptr<duckdb::DataChunk> pool_get() const;
  void pool_put(std::unique_ptr<duckdb::DataChunk> chunk) const;
  ApplyCfg();
  ~ApplyCfg();
};

struct ApplyOp
{
  bool del;
  bool upd;
  std::string vals;
};

struct ApplyPart
{
  std::shared_ptr<const ApplyCfg> cfg;
  std::vector<ApplyOp> ops;
  std::unique_ptr<duckdb::ColumnDataCollection> rows;
  std::unique_ptr<duckdb::DataChunk> chunk;
  ApplyPart();
  ApplyPart(ApplyPart &&);
  ApplyPart &operator=(ApplyPart &&);
  ~ApplyPart();
};

class DeltaAppender
{
public:
  int append_row_insert(TABLE *table, ulonglong trx_no,
                        const MY_BITMAP *blob_type_map);

  int append_row_update(TABLE *table, ulonglong trx_no, const uchar *old_row);

  int append_row_delete(TABLE *table, ulonglong trx_no,
                        const uchar *old_row= nullptr);

  static bool field_value(Field *field, const duckdb::LogicalType &type,
                          duckdb::Value &out);

  static std::string buf_table_name(std::string db, std::string tb)
  {
    return db + "_rds_buf_" + tb;
  }

  DeltaAppender(std::shared_ptr<duckdb::Connection> con, std::string db,
                std::string tb, bool use_tmp_table, bool in_place= false)
      : m_use_tmp_table(use_tmp_table), m_in_place(use_tmp_table && in_place),
        m_schema_name(db), m_table_name(tb), m_con(con)
  {
  }

  bool Initialize(TABLE *table);

  int append_mysql_field(const Field *field,
                         const MY_BITMAP *blob_type_map= nullptr);

  DeltaAppender()= default;

  ~DeltaAppender()
  {
    bg_join();
    cleanup();
  }

  bool flush(bool idempotent_flag, uint64_t &missing_rows);

  void txn_mark();

  bool txn_rollback();

  bool txn_touched() const;

  void discard();

  void cleanup();

  const std::string &last_error() const { return m_last_error; }

  const std::vector<std::string> &delete_keys() const { return m_delete_keys; }

  bool reusable(TABLE *table, bool use_tmp_table, bool in_place) const;

  bool insertion_order_kept() const;

  bool idle() const { return m_row_count == 0; }

  int key_state(TABLE *table, const uchar *rec) const;

  void set_log_ops(bool on) { m_log_ops= on; }

  bool logged() const;

  size_t logged_ops() const { return m_ops.size(); }

  bool take_txn(ApplyPart &out);

  bool init_like(const ApplyCfg &cfg);

  bool same_cfg(const ApplyCfg &cfg) const;

  bool replay(ApplyPart &part);

private:
  struct KeyState
  {
    bool last_del;
    uint32_t n_ops;
    uint32_t n_ins;
    bool first_del;
  };

  struct TxnMark
  {
    uint64_t row_count{0};
    uint64_t buffered{0};
    int64_t expected_deletes{0};
    bool simple{true};
    bool has_insert{false};
    bool has_update{false};
    bool has_delete{false};
    size_t lit_keys{0};
    size_t delete_keys{0};
    uint64_t appender_rows{0};
    uint64_t pushed{0};
  };

  uint64_t appender_buffered() const;

  void generateQuery(std::stringstream &ss, bool delete_flag);

  void note_key(std::string key, bool del);

  void reset_cycle();

  bool compute_boundary();

  bool has_local_rows();

  bool run_query(const std::string &sql, int64_t *count= nullptr);

  bool delete_key_chunks(const std::vector<std::string> &keys,
                         const std::string &cond, int64_t *count);

  int delete_keys_by_index(const std::vector<std::string> &keys,
                           int64_t *count);

  bool flush_direct(bool idempotent_flag, uint64_t &missing_rows);

  bool flush_in_place(uint64_t &missing_rows);
  bool filter_buffered(const std::vector<std::string> &drop,
                       const std::vector<std::string> &keep);

  void flush_appender(duckdb::Appender &app);

  bool bg_handoff();

  bool bg_join();

  enum class AppendKind : unsigned char
  {
    GENERIC,
    I8,
    I16,
    I24,
    I32,
    I64,
    U8,
    U16,
    U24,
    U32,
    U64,
    F32,
    F64,
    VARCHAR_TEXT,
    CHAR_TEXT
  };

  void build_append_plan(TABLE *table);

  bool append_fast(const Field *field, AppendKind kind,
                   const MY_BITMAP *blob_type_map, duckdb::Vector &vec,
                   duckdb::idx_t row);

  std::vector<AppendKind> m_append_plan;

  bool m_use_tmp_table;
  bool m_in_place;
  bool m_in_update{false};
  bool m_set_all{false};
  std::vector<bool> m_changed;
  std::vector<std::string> m_field_names;

  std::string m_schema_name;
  std::string m_table_name;
  std::string m_tmp_table_name;

  MY_BITMAP m_pk_bitmap{};
  std::string m_pk_list{""};
  std::string m_col_list{""};

  uint64_t m_row_count{0};
  std::string m_last_error;
  std::vector<std::string> m_delete_keys;
  std::vector<std::string> m_lit_keys;
  int m_lit_pk_field{-1};
  std::string m_lit_pk_name;
  bool m_direct{false};
  bool m_simple{true};
  int64_t m_expected_deletes{0};
  int64_t m_boundary{0};
  uint64_t m_buffered{0};
  uint64_t m_pushed{0};
  static const uint64_t direct_boundary_rows= 100000;
  std::string m_def_version;
  std::unordered_map<std::string, KeyState> m_key_state;
  bool m_has_insert{false};
  bool m_has_update{false};
  bool m_has_delete{false};
  TxnMark m_mark;
  std::vector<std::pair<std::string, std::optional<KeyState>>> m_undo;
  bool m_log_ops{false};
  std::vector<ApplyOp> m_ops;
  uint64_t m_ops_rows{0};
  uint64_t m_ops_ins{0};
  std::shared_ptr<const ApplyCfg> m_cfg;

  std::shared_ptr<duckdb::Connection> m_con;

  std::unique_ptr<duckdb::Appender> m_appender;

  static const uint64_t bg_flush_rows= 102400;
  std::unique_ptr<duckdb::Appender> m_spare;
  std::thread m_bg;
  std::string m_bg_error;
  bool m_bg_failed{false};
};

class DeltaAppenders
{
public:
  DeltaAppenders(std::shared_ptr<duckdb::Connection> con)
      : m_con(con), m_append_infos(), m_epoch(next_epoch())
  {
  }

  uint64_t epoch() const { return m_epoch; }

  ~DeltaAppenders()= default;

  void delete_appender(std::string &db, std::string &tb);

  bool flush_all(bool idempotent_flag, std::string &error_msg,
                 uint64_t *missing_rows= nullptr);

  void txn_mark_all();

  bool txn_rollback_all();

  bool txn_touched() const;

  void discard_all();

  bool is_empty() { return m_append_infos.empty(); }

  bool all_idle() const
  {
    for (auto &pair : m_append_infos)
      if (!pair.second->idle())
        return false;
    return true;
  }

  bool pending(const std::string &db, const std::string &tb) const
  {
    auto it= m_append_infos.find(std::make_pair(db, tb));
    return it != m_append_infos.end() && !it->second->idle();
  }

  void collect_delete_keys(std::vector<std::string> &keys);

  void collect_gtid_pos_tables(std::vector<std::string> &tables);

  DeltaAppender *get_appender(std::string &db, std::string &tb,
                              bool insert_only, TABLE *table,
                              bool in_place= false);

  DeltaAppender *find_appender(const std::string &db, const std::string &tb);

  void set_log_ops(bool on);

  bool all_logged() const;

  bool take_txn(std::vector<ApplyPart> &parts);

  DeltaAppender *get_appender_like(const ApplyCfg &cfg);

  bool any_pending() const;

  bool ops_over(size_t n) const;

private:
  static uint64_t next_epoch()
  {
    static std::atomic<uint64_t> counter{0};
    return ++counter;
  }
  static const size_t max_kept_appenders= 64;

  std::shared_ptr<duckdb::Connection> m_con;

  std::map<std::pair<std::string, std::string>, std::unique_ptr<DeltaAppender>>
      m_append_infos;
  uint64_t m_epoch;
  bool m_log_ops{false};
};
