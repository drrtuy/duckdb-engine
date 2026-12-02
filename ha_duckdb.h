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

#ifndef HA_DUCKDB_H
#define HA_DUCKDB_H

#include <sys/types.h>
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "my_global.h"
#include "my_base.h"
#include "my_compiler.h"
#include "handler.h"
#include "thr_lock.h"
#include "sql_class.h"
#include "sql_show.h"

#undef UNKNOWN

#include "duckdb.hpp"
#include "duckdb/common/types.hpp"

#include "duckdb_handler_errors.h"
#include "duckdb_select.h"
#include "duckdb_index_lookup.h"

extern handlerton *duckdb_hton;

/*
  For function plugins with side effects, as the server does for
  LOAD_FILE(): the statement is unsafe for statement-based binlogging and is
  never served from the query cache.
*/
void duckdb_mark_side_effect_call(THD *thd);

/* Raises a DuckDB error, or the kill message if the THD was killed. */
void report_duckdb_error(THD *thd, const std::string &error);
struct Key_filter;
struct Pk_bound;
struct Key_filter_txn;

namespace myduck
{
bool key_has_index(const TABLE *table, uint keyno);
void count_select_pushdown();

struct Key_row_change
{
  std::string schema;
  std::string table;
  std::string index;
  std::vector<std::string> column_names;
  std::vector<uint> key_columns;
  std::vector<duckdb::Value> key;
  bool update= false;
  std::vector<uint> set_columns;
  std::function<bool(uint, const duckdb::LogicalType &, duckdb::Value &)>
      old_value;
  std::function<bool(uint, const duckdb::LogicalType &, duckdb::Value &)>
      new_value;
};

int key_row_change(duckdb::ClientContext &context, const Key_row_change &c,
                   std::string &error);

bool key_rows_ready(duckdb::ClientContext &context, const std::string &schema,
                    const std::string &table, const std::string &index,
                    const std::vector<uint> &key_columns);
}

/** @brief
  Duckdb_share is a class that will be shared among all open handlers.
*/
class Duckdb_share : public Handler_share
{
public:
  THR_LOCK lock;
  /*
    AUTO_INCREMENT block cache. Blocks are drawn from the table's DuckDB
    sequence in get_auto_increment(); the cache spreads the cost of that
    query over duckdb_autoinc_cache_size ids.

    The fast path claims ids with one CAS on the {next, end} pair. Both
    fields must move together: with independent atomics a reader could pair
    a stale bound with a fresh one and claim ids of a dropped block gap,
    which may belong to a DuckDB-side writer. The mutex only serializes
    block refills.
  */
  struct Autoinc_range
  {
    ulonglong next; ///< next unused id of the cached block
    ulonglong end;  ///< one past the last id of the cached block
  };
  alignas(16) std::atomic<Autoinc_range> autoinc_range{{0, 0}};
  mysql_mutex_t autoinc_refill_mutex;
  std::atomic<ulonglong> est_rows{0};
  std::atomic<ulonglong> est_time_us{0};
  std::mutex ndv_mutex;
  std::vector<ulonglong> ndv;
  Duckdb_share();
  ~Duckdb_share()
  {
    thr_lock_delete(&lock);
    mysql_mutex_destroy(&autoinc_refill_mutex);
  }
};

/** @brief
  Class definition for the DuckDB storage engine (MariaDB port)
*/
class ha_duckdb : public handler
{
  THR_LOCK_DATA lock;        ///< MariaDB lock
  Duckdb_share *share;       ///< Shared lock info
  Duckdb_share *get_share(); ///< Get the share

public:
  ha_duckdb(handlerton *hton, TABLE_SHARE *table_arg);
  ~ha_duckdb();

  const char *table_type() const override { return "DUCKDB"; }

  const char *index_type(uint) override { return "BTREE"; }

  ulonglong table_flags() const override
  {
    return (HA_BINLOG_STMT_CAPABLE | HA_BINLOG_ROW_CAPABLE |
            HA_NULL_IN_KEY | HA_CAN_INDEX_BLOBS |
            HA_PRIMARY_KEY_REQUIRED_FOR_DELETE |
            HA_PRIMARY_KEY_REQUIRED_FOR_POSITION |
            HA_CAN_DIRECT_UPDATE_AND_DELETE);
  }

  ulong index_flags(uint inx, uint part, bool all_parts) const override;

  uint max_supported_record_length() const override
  {
    return HA_MAX_REC_LENGTH;
  }

  uint max_supported_keys() const override { return MAX_KEY; }

  uint max_supported_key_parts() const override { return MAX_REF_PARTS; }

  uint max_supported_key_length() const override { return 10240; }

  uint max_supported_key_part_length() const override { return 3072; }

  IO_AND_CPU_COST scan_time() override
  {
    IO_AND_CPU_COST cost;
    cost.io= (double) (stats.records + stats.deleted) * DISK_READ_COST;
    cost.cpu= DUCKDB_QUERY_COST +
              (double) (share ? share->est_rows.load() : 0) * DUCKDB_ROW_COST;
    return cost;
  }

  IO_AND_CPU_COST keyread_time(uint index, ulong ranges, ha_rows rows,
                               ulonglong) override
  {
    if (!(index_flags(index, 0, true) & HA_READ_NEXT))
      return {DBL_MAX, DBL_MAX};
    if (rows <= (ha_rows) ranges * STANDARD_VECTOR_SIZE &&
        myduck::key_has_index(table, index))
      return {0, (double) ranges * DUCKDB_INDEX_LOOKUP_COST +
                     (double) rows * DUCKDB_ROW_COST};
    double lookup= DUCKDB_QUERY_COST;
    if (index != table_share->primary_key)
      lookup+= (double) (share ? share->est_rows.load() : 0) *
               DUCKDB_FILTER_ROW_COST;
    return {0, (double) ranges * lookup + (double) rows * DUCKDB_ROW_COST};
  }

  IO_AND_CPU_COST rnd_pos_time(ha_rows rows) override
  {
    return {0, (double) rows * DUCKDB_ROW_COST};
  }

  static constexpr double DUCKDB_QUERY_COST= 0.3;
  static constexpr double DUCKDB_ROW_COST= 0.0005;
  static constexpr double DUCKDB_INDEX_LOOKUP_COST= 0.03;
  static constexpr double DUCKDB_FILTER_ROW_COST= 0.0000002;
  static constexpr uint MRR_UNION_MAX= 16;
  static constexpr uint ART_MRR_MAX= 32;
  static constexpr ulonglong KC_WINDOW_START= 64;
  static constexpr ulonglong KC_WINDOW_MAX= 65536;
  static constexpr ulonglong KC_MAX_ROWS= 4000000;
  static constexpr ulonglong KC_WHOLE_MAX_BYTES= 128ULL << 20;

  /* Methods implemented in ha_duckdb.cc */
  int open(const char *name, int mode, uint test_if_locked) override;
  int close(void) override;

  int write_row(const uchar *buf) override;
  void get_auto_increment(ulonglong offset, ulonglong increment,
                          ulonglong nb_desired_values, ulonglong *first_value,
                          ulonglong *nb_reserved_values) override;
  int update_row(const uchar *old_data, const uchar *new_data) override;
  int delete_row(const uchar *buf) override;

  int index_init(uint idx, bool sorted) override;
  int index_end() override;
  int index_read_map(uchar *buf, const uchar *key, key_part_map keypart_map,
                     enum ha_rkey_function find_flag) override;
  int index_next(uchar *buf) override;
  int read_range_first(const key_range *start_key, const key_range *end_key,
                       bool eq_range, bool sorted) override;
  int read_range_next() override;
  int index_prev(uchar *buf) override;
  int index_first(uchar *buf) override;
  int index_last(uchar *buf) override;

  ha_rows multi_range_read_info_const(uint keyno, RANGE_SEQ_IF *seq,
                                      void *seq_init_param, uint n_ranges,
                                      uint *bufsz, uint *flags,
                                      ha_rows limit,
                                      Cost_estimate *cost) override;
  ha_rows multi_range_read_info(uint keyno, uint n_ranges, uint keys,
                                uint key_parts, uint *bufsz, uint *flags,
                                Cost_estimate *cost) override;
  int multi_range_read_init(RANGE_SEQ_IF *seq, void *seq_init_param,
                            uint n_ranges, uint mode,
                            HANDLER_BUFFER *buf) override;
  int multi_range_read_next(range_id_t *range_info) override;

  int rnd_init(bool scan) override;
  int rnd_end() override;
  int rnd_next(uchar *buf) override;
  int rnd_pos(uchar *buf, uchar *pos) override;
  int rnd_pos_by_record(uchar *record) override;
  void position(const uchar *record) override;
  int info(uint) override;
  int extra(enum ha_extra_function operation) override;
  int external_lock(THD *thd, int lock_type) override;
  int start_stmt(THD *thd, thr_lock_type lock_type) override;
  int delete_all_rows(void) override;
  const COND *cond_push(const COND *cond) override;
  int direct_delete_rows_init() override;
  int direct_delete_rows(ha_rows *delete_rows) override;
  int direct_update_rows_init(List<Item> *update_fields) override;
  int direct_update_rows(ha_rows *update_rows, ha_rows *found_rows) override;
  ha_rows records() override;
  ha_rows records_in_range(uint inx, const key_range *min_key,
                           const key_range *max_key,
                           page_range *pages) override;
  int delete_table(const char *from) override;
  int rename_table(const char *from, const char *to) override;
  int create(const char *name, TABLE *form,
             HA_CREATE_INFO *create_info) override;
  int truncate() override;
  void start_bulk_insert(ha_rows rows, uint flags) override;
  int end_bulk_insert() override;
  int reset() override;

  uint lock_count(void) const override;
  THR_LOCK_DATA **store_lock(THD *thd, THR_LOCK_DATA **to,
                             enum thr_lock_type lock_type) override;

  enum_alter_inplace_result
  check_if_supported_inplace_alter(TABLE *altered_table,
                                   Alter_inplace_info *ha_alter_info) override;
  bool commit_inplace_alter_table(TABLE *altered_table,
                                  Alter_inplace_info *ha_alter_info,
                                  bool commit) override;

private:
  std::unique_ptr<duckdb::QueryResult> query_result;
  std::unique_ptr<duckdb::DataChunk> current_chunk;
  size_t current_row_index= 0;
  DuckdbChunkReader m_reader;
  bool m_scan_pending= false;
  std::string m_scan_where;
  std::vector<uchar> m_null_fill;
  bool m_scan_rowid= false;
  bool m_have_rowid= false;
  long long m_cur_rowid= 0;
  int start_scan();
  int run_scan_page();
  bool m_paged= false;
  bool m_page_local= false;
  long long m_page_next= 0;
  long long m_page_end= 0;
  long long m_local_end= 0;
  std::string m_page_query;
  void build_before_image_where();
  int prepare_read();
  void refresh_row_estimate();
  void refresh_key_estimate();
  void set_rec_per_key();
  int fetch_row(uchar *buf);
  void store_chunk_row(uchar *buf, duckdb::DataChunk &chunk,
                       DuckdbChunkReader &reader, size_t row, bool rowid);
  enum class Key_op { EQ, GE, GT, LE, LT };
  bool key_part_pushable(const KEY_PART_INFO *kp) const;
  int key_part_value(std::string &lit, const KEY_PART_INFO *kp,
                     const uchar *v) const;
  bool key_part_cond(std::string &out, const KEY_PART_INFO *kp,
                     const uchar *v, Key_op op) const;
  std::string key_range_where(const KEY *key_info, const uchar *lo,
                              uint lo_len, enum ha_rkey_function lo_flag,
                              const uchar *hi, uint hi_len,
                              enum ha_rkey_function hi_flag) const;
  bool table_read_only_in_stmt() const;
  std::string key_select_list();
  std::string key_query_table() const;
  int run_key_query(const std::string &where, bool order);
  int start_key_query(const std::string &query, bool tagged, bool projected);
  int key_lookup(const uchar *key, key_part_map keypart_map,
                 enum ha_rkey_function find_flag, const key_range *end_key,
                 bool order);
  int next_in_key_range(uchar *buf);
  bool key_row_in_range();
  struct Mrr_range
  {
    std::vector<uchar> lo;
    std::vector<uchar> hi;
    enum ha_rkey_function lo_flag;
    enum ha_rkey_function hi_flag;
    key_part_map lo_map;
    key_part_map hi_map;
    uint range_flag;
    range_id_t ptr;
  };
  bool mrr_batchable(uint keyno) const;
  int mrr_start_query();
  bool mrr_row_in_range(const Mrr_range &r);
  void mrr_match_row();
  int mrr_next(range_id_t *range_info);
  int mrr_next_per_range(range_id_t *range_info);
  std::vector<Mrr_range> m_mrr_ranges;
  std::unordered_multimap<ulong, uint> m_mrr_hash;
  std::vector<std::vector<uint>> m_mrr_branches;
  std::vector<uint> m_mrr_match;
  std::vector<uchar> m_mrr_keybuf;
  size_t m_mrr_match_pos= 0;
  size_t m_mrr_range_pos= 0;
  uint m_mrr_key_len= 0;
  uint m_mrr_parts= 0;
  bool m_mrr_own= false;
  bool m_mrr_points= false;
  bool m_mrr_union= false;
  bool m_mrr_per_range= false;
  bool m_mrr_in_range= false;
  bool m_mrr_no_assoc= false;
  std::vector<uint> m_proj;
  bool m_proj_active= false;
  struct Kc_row
  {
    ulong hash;
    uint32 chunk;
    uint32 row;
    bool operator<(const Kc_row &o) const { return hash < o.hash; }
  };
  void kc_reset();
  bool kc_eligible(uint parts) const;
  int kc_fill(const std::string &where, uint parts);
  int kc_serve_next(uchar *buf);
  int kc_lookup(uchar *buf, const uchar *key, key_part_map keypart_map);
  std::vector<std::unique_ptr<duckdb::DataChunk>> m_kc_chunks;
  std::vector<Kc_row> m_kc_rows;
  std::vector<uchar> m_kc_prefix;
  std::vector<uchar> m_kc_last_prefix;
  std::vector<uint> m_kc_proj;
  std::vector<Kc_row>::iterator m_kc_it, m_kc_end;
  DuckdbChunkReader m_kc_reader;
  uint32 m_kc_reader_chunk= UINT32_MAX;
  uint m_kc_parts= 0;
  uint m_kc_misses= 0;
  ulonglong m_kc_window= KC_WINDOW_START;
  longlong m_kc_lo= 0, m_kc_hi= 0, m_kc_last_v= 0;
  bool m_kc_valid= false;
  bool m_kc_whole= false;
  bool m_kc_proj_active= false;
  bool m_kc_serving= false;
  bool m_kc_have_last= false;
  bool m_kc_off= false;
  int art_lookup(uchar *buf, const uchar *key, key_part_map keypart_map);
  int art_range(const key_range *start_key, const key_range *end_key);
  int art_start(myduck::Index_scan &scan);
  int art_serve_next(uchar *buf);
  bool key_point_dml(bool update);
  int key_write(const uchar *old_row, const uchar *new_row);
  std::vector<bool> m_set_cols;
  unsigned long long m_set_query= 0;
  std::unique_ptr<duckdb::DataChunk> m_art_chunk;
  DuckdbChunkReader m_art_reader;
  size_t m_art_row= 0;
  bool m_art_serving= false;
  bool m_art_off= false;
  std::vector<uchar> m_lo_key;
  uint m_lo_len= 0;
  enum ha_rkey_function m_lo_flag= HA_READ_KEY_EXACT;
  bool m_idx_reading= false;
  MY_BITMAP m_blob_map;
  bool m_first_write{true};

  void init_row_reader();
  std::string qualified_name() const;
  std::string key_condition(const KEY *key, const uchar *rec) const;
  bool unique_checks_needed();
  bool pk_bound_usable();
  longlong pk_value(const uchar *rec) const;
  void raise_pk_bound(const uchar *rec);
  bool pk_above_bound(const uchar *rec);
  Pk_bound *pk_bound();
  duckdb::Connection *catalog_connection(
      std::shared_ptr<duckdb::Connection> &fresh);
  int find_key_row(const std::string &query, bool load_row, bool *found);
  int key_exists(uint keynr, const uchar *rec, bool *exists);
  int check_unique_write(const uchar *rec);
  int check_unique_update(const uchar *old_rec, const uchar *new_rec);
  int verify_pending_keys();
  int verify_bulk_rows();
  void undo_deferred_bulk();
  Key_filter *key_filter(uint keynr);
  bool key_filter_absent(uint keynr, const uchar *rec);
  void key_filter_add(const uchar *rec, const uchar *old_rec);
  bool scan_key_filter(uint keynr, Key_filter *kf);
  Key_filter_txn *key_filter_txn(uint keynr, bool create);
  std::vector<std::shared_ptr<Key_filter>> m_filters;
  std::shared_ptr<Pk_bound> m_pk_bound;
  signed char m_checks_needed= -1;
  signed char m_pk_usable= -1;
  std::vector<Key_filter_txn *> m_key_txns;
  uint64_t m_key_txn_gen= 0;
  signed char m_private= -1;
  bool m_pk_bound_failed= false;
  bool m_pk_cached= false;
  longlong m_pk_cached_value= 0;
  uint m_dup_key= MAX_KEY;
  bool m_extra_ignore= false;
  bool m_extra_replace= false;
  bool m_extra_update= false;
  bool m_bulk= false;
  bool m_bulk_started= false;
  bool m_bulk_tracked= false;
  bool m_bulk_need_check= false;
  bool m_bulk_defer= false;
  longlong m_bulk_boundary= 0;
  std::vector<std::string> m_pending_keys;
  longlong m_pending_boundary= 0;
};

#endif // HA_DUCKDB_H
