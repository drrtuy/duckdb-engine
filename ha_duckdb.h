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
#include <string>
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

namespace duckdb
{
class DuckTransaction;
class RowGroupSegmentTree;
struct StorageIndex;
} // namespace duckdb

namespace myduck
{
struct DuckdbAssignments;
}
struct DmlQuery;

extern handlerton *duckdb_hton;

/*
  For function plugins with side effects, as the server does for
  LOAD_FILE(): the statement is unsafe for statement-based binlogging and is
  never served from the query cache.
*/
void duckdb_mark_side_effect_call(THD *thd);

/* Raises a DuckDB error, or the kill message if the THD was killed. */
/**
  Reports an error text of DuckDB: a duplicate key as ER_DUP_ENTRY, a number out
  of range as ER_DATA_OUT_OF_RANGE, a conflict with another transaction as
  ER_LOCK_DEADLOCK, else ER_GET_ERRMSG with the given number.
*/
bool is_duplicate_key_error(const std::string &error);
bool has_exact_decimals(const TABLE *table);
void report_duckdb_error(THD *thd, const std::string &error,
                         int number= HA_ERR_INTERNAL_ERROR);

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
  void note_given_id(ulonglong id);
  void forget_ids();
  /** The index of the primary key is over sort keys: 1, or -1 if not known */
  std::atomic<int> key_has_weights{-1};
  /** Some key of a _bin collation ends with a space: 1, -1 if not known */
  std::atomic<int> has_padded_keys{-1};
  /** DuckDB is known to enforce the primary key */
  std::atomic<bool> has_enforced_key{false};
  /** Its DECIMALs with more than 38 digits are no DOUBLE or text in DuckDB */
  std::atomic<bool> has_exact_decimals{false};
  mysql_mutex_t autoinc_refill_mutex;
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
struct KeyRule;

namespace myduck
{
struct KeyFilter;
}

class ha_duckdb : public handler
{
  THR_LOCK_DATA lock;        ///< MariaDB lock
  Duckdb_share *share;       ///< Shared lock info
  Duckdb_share *get_share(); ///< Get the share

public:
  ha_duckdb(handlerton *hton, TABLE_SHARE *table_arg);
  ~ha_duckdb();

  /** The primary key is unique as weights_of() says */
  bool key_has_weights(THD *thd);

  const char *table_type() const override { return "DUCKDB"; }

  /* Those of DuckDB are reported where they happen, with their text */
  void print_error(int error, myf errflag) override
  {
    if (error != HA_ERR_GENERIC || !ha_thd()->is_error())
      handler::print_error(error, errflag);
  }

  const char *index_type(uint) override { return "BTREE"; }

  /* Row events and other DuckDB clients do not invalidate the query cache */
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
            HA_CAN_DIRECT_UPDATE_AND_DELETE | HA_CAN_VIRTUAL_COLUMNS);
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
  int index_next(uchar *buf) override;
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
  int external_lock(THD *thd, int lock_type) override;
  /** Under LOCK TABLES the server calls this instead of external_lock(). */
  int start_stmt(THD *thd, thr_lock_type lock_type) override;
  int delete_all_rows(void) override;
  const COND *cond_push(const COND *cond) override;
  void cond_pop() override;
  int info_push(uint info_type, void *info) override;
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
  int create_in_duckdb(const char *name, TABLE *form,
                       HA_CREATE_INFO *create_info, bool own_transaction);
  int drop_in_duckdb(const char *name);

  struct NativeScan;
  int start_scan(key_part_map lookup_parts);
  int next_row_with_key(uchar *buf);
  std::string m_lookup_key;
  std::vector<String> m_read_blobs;
  struct SavedRows;
  std::unique_ptr<SavedRows> m_saved_rows;
  ulonglong save_current_row();
  ulonglong m_last_lookup_place= ULONGLONG_MAX;
  Item *m_pushed_condition= nullptr;
  List<Item> *m_update_values= nullptr;
  std::string m_direct_statement;
  std::string m_direct_conflict;
  std::string m_direct_where, m_direct_condition;
  std::unique_ptr<myduck::DuckdbAssignments> m_direct_update;
  /** If the direct UPDATE or DELETE finds its rows as a SELECT does */
  std::unique_ptr<DmlQuery> m_direct_query;
  duckdb::unique_ptr<duckdb::SQLStatement> m_direct_change;
  ha_rows m_direct_found_rows= 0;
  /** The init function has changed the rows already, and how many */
  bool m_is_changed_directly= false;
  /** The server starts a scan also for a direct UPDATE or DELETE, and reads none */
  bool m_is_direct= false;
  ha_rows m_direct_changed_rows= 0;
  int prepare_direct_delete();
  int prepare_direct_update(List<Item> *update_fields);
  bool can_change_in_one_pass();
  int change_in_one_pass();
  bool can_change_one_row();
  bool names_one_row(Item *condition);
  bool m_names_one_row= false;
  int change_one_row();
  void note_direct_change();
  bool build_direct_condition(Item *condition, std::string &where);
  int run_dml_query(
      const DmlQuery &query,
      duckdb::unique_ptr<duckdb::SQLStatement> statement,
      const std::function<void(duckdb::DataChunk &)> &use_chunk,
      std::string *conflict);
  int find_queried_rows(std::string *conflict);
  int save_queried_rows();
  int find_updated_rows(std::string *conflict);
  int change_directly(bool again, ha_rows &count, std::string *conflict);
  /** For a statement that goes on row by row */
  std::unique_ptr<std::vector<int64_t>> m_queried_rows;
  int query_matching_rows();
  /** DuckDB row id of the row in record[0], -1 if not known */
  longlong m_row_id= -1;
  bool m_looked_for_key= false;
  longlong ambiguous_row_id();
  void find_matching_rows(NativeScan &scan);
  std::string matching_rows();
  void read_in_key_order(NativeScan &scan);
  /** For this statement, see changes_keys_one_by_one() */
  bool m_read_in_key_order= false;
  void find_row_of_event(NativeScan &scan);
  void read_by_row_ids(NativeScan &scan, uint64_t count,
                       const std::string &query);
  void use_row_ids(NativeScan &scan);
  bool fetch_chunk();
  bool fetch_matching_rows(NativeScan &scan);
  struct DuplicateRow;
  std::unique_ptr<DuplicateRow> m_duplicate;
  bool m_reports_duplicates= false;
  uint m_duplicate_key= MAX_KEY;
  int find_duplicate(THD *thd, bool only_primary= false);
  bool may_have_padded_key(THD *thd);
  bool has_checked_primary_key(THD *thd) const;
  int lock_new_keys(THD *thd);
  std::vector<uint64_t> hash_row(const uchar *row);
  int claim_applied_row(THD *thd, bool is_new, const uchar *old_row= nullptr);
  int check_inserted_keys(THD *thd);
  enum class RowEvent { INSERT, UPDATE, DELETE };
  int stage_row(RowEvent event, const uchar *old_row);
  KeyRule key_rule(THD *thd, uint index);
  bool m_looks_for_padded_key= false;
  std::shared_ptr<myduck::KeyFilter> m_key_filter;
  int fill_key_filter(THD *thd);
  int check_key_filter(THD *thd, bool *may_be_taken);
  void store_duplicate(uchar *buf);
  void store_row(const duckdb::DataChunk &chunk, size_t row,
                 const std::vector<Field *> &fields, uchar *buf);
  std::unique_ptr<NativeScan> scan_state;
  duckdb::weak_ptr<duckdb::RowGroupSegmentTree> m_loaded_row_groups;
  void note_given_id();
  void move_sequence();
  ulonglong next_id();
  void return_ids(duckdb::Connection &con);
  ulonglong m_highest_written_id= 0;
  bool m_in_bulk_insert= false;
  void open_native_scan(duckdb::ClientContext &context,
                        duckdb::DuckTransaction &transaction, NativeScan &scan,
                        const duckdb::vector<duckdb::StorageIndex> &columns);
  std::unique_ptr<duckdb::DataChunk> current_chunk;
  size_t current_row_index= 0;
  MY_BITMAP m_blob_map;
  bool m_first_write{true};
  /** An error of this statement can have a handler in a stored program */
  bool m_may_handle_errors= false;
  query_id_t m_errors_checked= 0;
  Duckdb_share::Autoinc_range m_generated_ids{0, 0};
  bool has_generated_key() const;
  void add_to_key_filter(THD *thd);
};

#endif // HA_DUCKDB_H
