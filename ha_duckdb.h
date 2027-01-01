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

#include <chrono>
#include <sys/types.h>
#include <atomic>
#include <memory>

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

namespace duckdb
{
class DuckTransaction;
class RowGroupSegmentTree;
struct StorageIndex;
} // namespace duckdb

extern handlerton *duckdb_hton;

/*
  For function plugins with side effects, as the server does for
  LOAD_FILE(): the statement is unsafe for statement-based binlogging and is
  never served from the query cache.
*/
void duckdb_mark_side_effect_call(THD *thd);

/* Raises a DuckDB error, or the kill message if the THD was killed. */
void report_duckdb_error(THD *thd, const std::string &error,
                         int number= HA_ERR_INTERNAL_ERROR,
                         const char *from= "DuckDB");
void report_batch_error(THD *thd, const std::string &error,
                        int number= HA_ERR_INTERNAL_ERROR,
                        const char *from= "DuckDB");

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
  /** The highest id that a statement gave a row itself */
  std::atomic<ulonglong> highest_given_id{0};
  /** The sequence is known to stand here or further, 0 if not known */
  std::atomic<ulonglong> sequence_next{0};
  std::atomic<uint64_t> loaded_files{0};
  std::atomic<uint64_t> stored_checked{0};
  void note_given_id(ulonglong id);
  void forget_ids();
  ulonglong autoinc_block{0};
  mysql_mutex_t autoinc_refill_mutex;
  Duckdb_share();
  ~Duckdb_share()
  {
    thr_lock_delete(&lock);
    mysql_mutex_destroy(&autoinc_refill_mutex);
  }
};

namespace myduck
{
struct Session;
}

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

  uint8 table_cache_type() override { return HA_CACHE_TBL_NOCACHE; }

  ulonglong table_flags() const override
  {
#ifdef HA_NO_ONLINE_ALTER
    /* The changes of other sessions would have to be found by key in the copy */
    static constexpr ulonglong ONLINE_ALTER= HA_NO_ONLINE_ALTER;
#else
    static constexpr ulonglong ONLINE_ALTER= 0;
#endif
    return (ONLINE_ALTER | HA_BINLOG_STMT_CAPABLE | HA_BINLOG_ROW_CAPABLE |
            HA_NULL_IN_KEY | HA_CAN_INDEX_BLOBS |
            HA_PRIMARY_KEY_REQUIRED_FOR_DELETE |
            HA_PRIMARY_KEY_REQUIRED_FOR_POSITION |
            HA_CAN_DIRECT_UPDATE_AND_DELETE);
  }

  ulong index_flags(uint inx, uint part, bool all_parts) const override
  {
    return 0;
  }

  uint max_supported_record_length() const override
  {
    return HA_MAX_REC_LENGTH;
  }

  uint max_supported_keys() const override { return MAX_KEY; }

  uint max_supported_key_parts() const override { return MAX_REF_PARTS; }

  uint max_supported_key_length() const override { return 10240; }

  /* As InnoDB */
  uint max_supported_key_part_length() const override
  {
    return MAX_DATA_LENGTH_FOR_KEY;
  }

  IO_AND_CPU_COST scan_time() override
  {
    IO_AND_CPU_COST cost;
    cost.io= (double) (stats.records + stats.deleted) * DISK_READ_COST;
    cost.cpu= 0;
    return cost;
  }

  IO_AND_CPU_COST keyread_time(uint, ulong, ha_rows, ulonglong) override
  {
    return {DBL_MAX, DBL_MAX};
  }

  /* Methods implemented in ha_duckdb.cc */
  int open(const char *name, int mode, uint test_if_locked) override;
  int close(void) override;

  int write_row(const uchar *buf) override;
  void start_bulk_insert(ha_rows rows, uint flags) override;
  int end_bulk_insert() override;
  void get_auto_increment(ulonglong offset, ulonglong increment,
                          ulonglong nb_desired_values, ulonglong *first_value,
                          ulonglong *nb_reserved_values) override;
  int update_row(const uchar *old_data, const uchar *new_data) override;
  int delete_row(const uchar *buf) override;

  int index_read_map(uchar *buf, const uchar *key, key_part_map keypart_map,
                     enum ha_rkey_function find_flag) override;
  int index_next_same(uchar *buf, const uchar *key, uint length) override;
  int index_end() override;
  int index_next(uchar *) override;
  int index_prev(uchar *buf) override;
  int index_first(uchar *buf) override;
  int index_last(uchar *buf) override;

  int reset() override;
  int rnd_init(bool scan) override;
  int rnd_end() override;
  int rnd_next(uchar *buf) override;
  int rnd_pos(uchar *buf, uchar *pos) override;
  int rnd_pos_by_record(uchar *record) override;
  void position(const uchar *record) override;
  void update_create_info(HA_CREATE_INFO *create_info) override;
  int info(uint) override;
  int extra(enum ha_extra_function operation) override;
  void print_error(int error, myf errflag) override
  {
    THD *thd= ha_thd();
    if (thd->is_error() &&
        (thd->get_stmt_da()->sql_errno() == ER_DUP_ENTRY ||
         thd->get_stmt_da()->sql_errno() == ER_LOCK_DEADLOCK ||
         thd->get_stmt_da()->sql_errno() == ER_LOCK_WAIT_TIMEOUT))
      errflag&= ~ME_FATAL;
    handler::print_error(error, errflag);
  }
  int external_lock(THD *thd, int lock_type) override;
  /** Under LOCK TABLES the server calls this instead of external_lock(). */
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

  uint lock_count(void) const override;
  THR_LOCK_DATA **store_lock(THD *thd, THR_LOCK_DATA **to,
                             enum thr_lock_type lock_type) override;

  /**
    Refuse to move a table that takes part in a FOREIGN KEY to another
    engine: the other engine would create it without the constraint.
    Reports its own error when it refuses, or when the DuckDB lookup fails.
  */
  bool can_switch_engines() override;

  enum_alter_inplace_result
  check_if_supported_inplace_alter(TABLE *altered_table,
                                   Alter_inplace_info *ha_alter_info) override;
  bool commit_inplace_alter_table(TABLE *altered_table,
                                  Alter_inplace_info *ha_alter_info,
                                  bool commit) override;

private:
  struct DuplicateRow;
  std::unique_ptr<DuplicateRow> m_duplicate;
  struct KeyFilter;
  std::unique_ptr<KeyFilter> m_key_filter;
  struct KeyProbe;
  std::unique_ptr<KeyProbe> m_key_probe;
  bool new_primary_key(THD *thd);
  bool m_reports_duplicates= false;
  ulonglong m_time_keys_query_id= 0;
  std::vector<int64_t> m_time_keys;
  bool m_changes_found_row= false;
  int find_duplicate(THD *thd);
  int read_key(THD *thd, const std::vector<Field *> &fields,
               bool claim= false);
  int store_duplicate(uchar *buf);
  bool may_wait_for_rows(THD *thd);
  bool claim_key(THD *thd, bool keep);
  int claim_new_key(THD *thd, bool keep);
  duckdb::shared_ptr<myduck::Session> m_key_claims;
  uint64_t m_key_claims_table= 0;
  query_id_t m_key_claims_query= 0;
  int read_row(uchar *buf);
  int claim_first_row(uchar *buf);
  int claim_statement_rows(uchar *buf);
  int wait_for_claimed_row();
  bool m_holds_table= false;
  void let_table_go();
  int claim_changed_row();
  int read_first_row_with_key(uchar *buf);
  duckdb::shared_ptr<myduck::Session> m_claims;
  uint64_t m_claims_table= 0;
  bool m_claims_first_row= false;
  query_id_t m_claimed_query= 0;
  std::chrono::steady_clock::time_point m_lock_deadline;
  key_part_map m_lookup_parts= 0;
  int find_duplicate_after_row_locks(THD *thd);
  void read_highest_keys(THD *thd);
  int fill_key_filter(THD *thd);
  int check_key_filter(THD *thd, bool *may_be_taken, bool *added);
  struct NativeScan;
  int start_scan(key_part_map lookup_parts);
  int next_row_with_key(uchar *buf);
  std::string m_lookup_key;
  std::vector<String> m_read_blobs;
  struct RowSource;
  std::unique_ptr<RowSource> m_row_source;
  static constexpr longlong NO_ROW= -1;
  longlong current_row_id() const;
  void keep_row_ids();
  longlong m_last_lookup_row= NO_ROW;
  /** DuckDB row id of the row in record[0], -1 if not known */
  longlong m_row_id= -1;
  const int64_t *m_chunk_row_ids= nullptr;
  longlong ambiguous_row_id();
  signed char m_names_rows= -1;
  signed char m_enforced_key= -1;
  bool enforces_primary_key();
  bool can_name_rows();
  bool can_read_again();
  bool needs_single_rows();
  int refuse_time_key();
  bool is_in_printed_key(THD *thd, Field *field, bool *is_key);
  void find_row_of_event(NativeScan &scan);
  void read_by_row_ids(NativeScan &scan, const std::string &query);
  void use_row_ids(NativeScan &scan);
  bool fetch_chunk();
  bool fetch_matching_rows(NativeScan &scan);
  bool store_row(const duckdb::DataChunk &chunk, size_t row,
                 const std::vector<Field *> &fields, uchar *buf);
  std::unique_ptr<NativeScan> scan_state;
  duckdb::weak_ptr<duckdb::RowGroupSegmentTree> m_loaded_row_groups;
  void note_given_id();
  void note_highest_id();
  void move_sequence();
  ulonglong next_id();
  void return_ids(duckdb::Connection &con);
  ulonglong m_highest_written_id= 0;
  bool m_in_bulk_insert= false;
  void open_native_scan(duckdb::ClientContext &context,
                        duckdb::DuckTransaction &transaction, NativeScan &scan,
                        const duckdb::vector<duckdb::StorageIndex> &columns);
  duckdb::unique_ptr<duckdb::DataChunk> current_chunk;
  size_t current_row_index= 0;
  MY_BITMAP m_blob_map;
  bool m_first_write{true};
};

#endif // HA_DUCKDB_H
