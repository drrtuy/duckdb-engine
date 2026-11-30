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
#include "log.h"

#undef UNKNOWN

#include "delta_appender.h"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/transaction/local_storage.hpp"
#include "duckdb/catalog/catalog_entry/duck_table_entry.hpp"
#include "duckdb/execution/index/art/art.hpp"
#include "duckdb/execution/index/art/art_key.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/storage/table/data_table_info.hpp"
#include "duckdb/storage/table/delete_state.hpp"
#include "duckdb/storage/table/scan_state.hpp"
#include "duckdb/storage/table/table_index_list.hpp"
#include "duckdb/transaction/duck_transaction.hpp"
#include "duckdb/transaction/duck_transaction_manager.hpp"
#include "duckdb/transaction/meta_transaction.hpp"
#include "duckdb/common/enums/database_modification_type.hpp"
#include <unordered_set>
#include "duckdb/storage/data_table.hpp"
#include "duckdb_query.h"
#include "duckdb/catalog/catalog_entry/duck_table_entry.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/transaction/meta_transaction.hpp"
#include "duckdb_config.h"
#include "ddl_convertor.h"
#include "duckdb_timezone.h"
#include "duckdb_handler_errors.h"
#include "my_decimal.h"

#include "duckdb/common/constants.hpp"
#include "duckdb/common/hugeint.hpp"
#include "duckdb/common/types/decimal.hpp"
#include "duckdb/main/settings.hpp"

#include <algorithm>
#include <functional>
#include <sstream>

#define DIG_PER_DEC1 9
#define DIG_BASE 1000000000
#define ROUND_UP(X) (((X) + DIG_PER_DEC1 - 1) / DIG_PER_DEC1)
static const decimal_digit_t powers10[DIG_PER_DEC1 + 1]= {
    1, 10, 100, 1000, 10000, 100000, 1000000, 10000000, 100000000, 1000000000};

static int my_decimal_actual_intg(const my_decimal *from)
{
  int intg= from->intg;
  const decimal_digit_t *buf= from->buf;
  if (intg == 0)
    return 0;
  int complete_groups= ROUND_UP(intg);
  int i= 0;
  while (i < complete_groups && buf[i] == 0)
    i++;
  if (i >= complete_groups)
    return 0;
  int digits= 0;
  decimal_digit_t temp= buf[i];
  while (temp > 0)
  {
    temp/= 10;
    digits++;
  }
  return digits + (complete_groups - i - 1) * DIG_PER_DEC1;
}

template <typename T>
static T get_duckdb_decimal(const my_decimal &from, int fixed_decimal)
{
  T res{0};
  decimal_digit_t *buf= from.buf;
  int intg= from.intg, frac= from.frac, fill= fixed_decimal - frac;
  bool sign= from.sign();

  auto update_res= [&](longlong digit) {
    if (sign)
      res-= digit;
    else
      res+= digit;
  };

  for (; intg > 0; intg-= DIG_PER_DEC1)
  {
    res*= DIG_BASE;
    update_res(*buf++);
  }

  for (; frac >= DIG_PER_DEC1; frac-= DIG_PER_DEC1)
  {
    res*= DIG_BASE;
    update_res(*buf++);
  }

  if (frac > 0)
  {
    res*= powers10[frac];
    update_res(*buf / powers10[DIG_PER_DEC1 - frac]);
  }

  if (fill > 0)
    res*= powers10[fill];

  return res;
}

bool DeltaAppender::run_query(const std::string &sql, int64_t *count)
{
  auto ret= myduck::duckdb_query(*m_con, sql);
  if (ret->HasError())
  {
    sql_print_error("DuckDB: DeltaAppender query failed on %s.%s: %s",
                    m_schema_name.c_str(), m_table_name.c_str(),
                    ret->GetError().c_str());
    m_last_error= ret->GetError();
    return true;
  }
  if (count)
    *count= ret->RowCount() > 0 ? ret->Collection().GetValue(0, 0).GetValue<int64_t>() : 0;
  return false;
}

static bool local_rows_exist(duckdb::Connection &con,
                             const std::string &schema,
                             const std::string &table_name)
{
  bool found= true;
  try
  {
    auto &context= *con.context;
    context.RunFunctionInTransaction([&]() {
      auto entry= myduck::find_table_entry(context, schema, table_name);
      if (!entry)
        return;
      auto &table= entry->Cast<duckdb::TableCatalogEntry>();
      found= duckdb::LocalStorage::Get(context, table.ParentCatalog())
                 .Find(table.GetStorage());
    });
  }
  catch (std::exception &)
  {
    found= true;
  }
  return found;
}

bool duckdb_local_row_boundary(duckdb::Connection &con,
                               const std::string &schema,
                               const std::string &table, int64_t &boundary,
                               std::string &error)
{
  if (!local_rows_exist(con, schema, table))
  {
    boundary= duckdb::MAX_ROW_ID;
    return false;
  }
  std::string sql= "SELECT max(rowid) FROM " +
                   quote_duckdb_identifier(schema) + "." +
                   quote_duckdb_identifier(table) +
                   " WHERE rowid >= " + std::to_string(duckdb::MAX_ROW_ID);
  auto ret= myduck::duckdb_query(con, sql);
  if (ret->HasError())
  {
    error= ret->GetError();
    return true;
  }
  duckdb::Value v= ret->Collection().GetValue(0, 0);
  boundary= v.IsNull() ? duckdb::MAX_ROW_ID : v.GetValue<int64_t>() + 1;
  return false;
}

bool DeltaAppender::has_local_rows()
{
  return local_rows_exist(*m_con, m_schema_name, m_table_name);
}

bool DeltaAppender::compute_boundary()
{
  if (duckdb_local_row_boundary(*m_con, m_schema_name, m_table_name,
                                m_boundary, m_last_error))
  {
    sql_print_error("DuckDB: DeltaAppender query failed on %s.%s: %s",
                    m_schema_name.c_str(), m_table_name.c_str(),
                    m_last_error.c_str());
    return true;
  }
  return false;
}

int DeltaAppender::key_state(TABLE *table, const uchar *rec) const
{
  if (!m_use_tmp_table)
    return -1;
  std::string vals;
  char kbuf[64];
  String kstr(kbuf, sizeof(kbuf), &my_charset_bin);
  my_ptrdiff_t diff= rec - table->record[0];
  for (uint i= 0; i < table->s->fields; i++)
  {
    if (!bitmap_is_set(&m_pk_bitmap, i))
      continue;
    Field *field= table->field[i];
    field->move_field_offset(diff);
    field->val_str(&kstr);
    field->move_field_offset(-diff);
    vals+= '\0';
    vals.append(kstr.ptr(), kstr.length());
  }
  auto it= m_key_state.find(vals);
  if (it == m_key_state.end())
    return -1;
  return it->second.last_del ? 0 : 1;
}

namespace
{
struct AppenderAccess : duckdb::BaseAppender
{
  static duckdb::DataChunk &get_chunk(duckdb::BaseAppender &a)
  {
    return a.*(&AppenderAccess::chunk);
  }
  static duckdb::idx_t &get_column(duckdb::BaseAppender &a)
  {
    return a.*(&AppenderAccess::column);
  }
  static duckdb::ColumnDataCollection *get_collection(duckdb::BaseAppender &a)
  {
    return (a.*(&AppenderAccess::collection)).get();
  }
  static void flush_chunk(duckdb::BaseAppender &a)
  {
    (a.*(&AppenderAccess::FlushChunk))();
  }
  static duckdb::unique_ptr<duckdb::ColumnDataCollection> &
  collection_ref(duckdb::BaseAppender &a)
  {
    return a.*(&AppenderAccess::collection);
  }
};

struct ArtAccess : duckdb::ART
{
  static duckdb::annotated_mutex &index_lock(const duckdb::ART &a)
  {
    return const_cast<duckdb::ART &>(a).*(&ArtAccess::lock);
  }
};

using ArtSearchEqual= bool (duckdb::ART::*)(const duckdb::ARTKey &,
                                            duckdb::idx_t,
                                            duckdb::set<duckdb::row_t> &) const;

ArtSearchEqual art_search_equal();

template <ArtSearchEqual F> struct ArtSearchEqualAccess
{
  friend ArtSearchEqual art_search_equal() { return F; }
};

template struct ArtSearchEqualAccess<&duckdb::ART::SearchEqual>;

bool read_int_key(duckdb::Vector &v, duckdb::idx_t row, int64_t &out)
{
  if (!duckdb::FlatVector::Validity(v).RowIsValid(row))
    return false;
  switch (v.GetType().id())
  {
  case duckdb::LogicalTypeId::TINYINT:
    out= duckdb::FlatVector::GetData<int8_t>(v)[row];
    return true;
  case duckdb::LogicalTypeId::SMALLINT:
    out= duckdb::FlatVector::GetData<int16_t>(v)[row];
    return true;
  case duckdb::LogicalTypeId::INTEGER:
    out= duckdb::FlatVector::GetData<int32_t>(v)[row];
    return true;
  case duckdb::LogicalTypeId::BIGINT:
    out= duckdb::FlatVector::GetData<int64_t>(v)[row];
    return true;
  case duckdb::LogicalTypeId::UTINYINT:
    out= duckdb::FlatVector::GetData<uint8_t>(v)[row];
    return true;
  case duckdb::LogicalTypeId::USMALLINT:
    out= duckdb::FlatVector::GetData<uint16_t>(v)[row];
    return true;
  case duckdb::LogicalTypeId::UINTEGER:
    out= duckdb::FlatVector::GetData<uint32_t>(v)[row];
    return true;
  case duckdb::LogicalTypeId::UBIGINT:
    out= (int64_t) duckdb::FlatVector::GetData<uint64_t>(v)[row];
    return true;
  default:
    return false;
  }
}
} // namespace

uint64_t DeltaAppender::appender_buffered() const
{
  if (!m_appender)
    return 0;
  auto *coll= AppenderAccess::get_collection(*m_appender);
  return (coll ? coll->Count() : 0) + AppenderAccess::get_chunk(*m_appender).size();
}

void DeltaAppender::txn_mark()
{
  bg_join();
  m_mark.row_count= m_row_count;
  m_mark.buffered= m_buffered;
  m_mark.expected_deletes= m_expected_deletes;
  m_mark.simple= m_simple;
  m_mark.has_insert= m_has_insert;
  m_mark.has_update= m_has_update;
  m_mark.has_delete= m_has_delete;
  m_mark.lit_keys= m_lit_keys.size();
  m_mark.delete_keys= m_delete_keys.size();
  m_mark.appender_rows= appender_buffered();
  m_mark.pushed= m_pushed;
  m_undo.clear();
}

bool DeltaAppender::txn_touched() const
{
  return m_row_count != m_mark.row_count || !m_undo.empty();
}

bool DeltaAppender::txn_rollback()
{
  if (bg_join())
    return true;
  if (!txn_touched())
    return false;
  if (m_appender)
  {
    duckdb::DataChunk &chunk= AppenderAccess::get_chunk(*m_appender);
    uint64_t now= appender_buffered();
    if (now < m_mark.appender_rows)
      return true;
    uint64_t drop= now - m_mark.appender_rows;
    if (drop != m_pushed - m_mark.pushed)
      return true;
    duckdb::idx_t &column= AppenderAccess::get_column(*m_appender);
    if (drop > chunk.size())
      return true;
    for (auto &vec : chunk.data)
      if (vec.GetType().IsNested())
        return true;
    duckdb::idx_t keep= chunk.size() - drop;
    duckdb::idx_t upto= chunk.size() + (column ? 1 : 0);
    if (upto > chunk.GetCapacity())
      upto= chunk.GetCapacity();
    for (auto &vec : chunk.data)
    {
      auto &validity= duckdb::FlatVector::ValidityMutable(vec);
      for (duckdb::idx_t r= keep; r < upto; r++)
        validity.SetValid(r);
    }
    chunk.SetCardinality(keep);
    column= 0;
  }
  for (auto it= m_undo.rbegin(); it != m_undo.rend(); ++it)
  {
    if (it->second)
      m_key_state[it->first]= *it->second;
    else
      m_key_state.erase(it->first);
  }
  m_undo.clear();
  m_row_count= m_mark.row_count;
  m_buffered= m_mark.buffered;
  m_pushed= m_mark.pushed;
  m_expected_deletes= m_mark.expected_deletes;
  m_simple= m_mark.simple;
  m_has_insert= m_mark.has_insert;
  m_has_update= m_mark.has_update;
  m_has_delete= m_mark.has_delete;
  m_lit_keys.resize(m_mark.lit_keys);
  m_delete_keys.resize(m_mark.delete_keys);
  return false;
}

void DeltaAppender::note_key(std::string key, bool del)
{
  auto it= m_key_state.find(key);
  if (it == m_key_state.end())
  {
    m_undo.emplace_back(key, std::nullopt);
    if (del)
      m_expected_deletes++;
    m_key_state.emplace(std::move(key), KeyState{del, 1, del ? 0u : 1u, del});
    return;
  }
  m_undo.emplace_back(key, it->second);
  KeyState &ks= it->second;
  if (ks.last_del && !del && !m_in_update)
    m_set_all= true;
  if (ks.n_ops != 1 || !ks.last_del || del)
    m_simple= false;
  ks.n_ops++;
  ks.last_del= del;
  if (!del)
    ks.n_ins++;
}

void DeltaAppender::reset_cycle()
{
  m_row_count= 0;
  m_has_insert= false;
  m_has_update= false;
  m_has_delete= false;
  m_simple= true;
  m_expected_deletes= 0;
  m_boundary= 0;
  m_buffered= 0;
  m_pushed= 0;
  m_lit_keys.clear();
  m_delete_keys.clear();
  m_key_state.clear();
  m_undo.clear();
  m_mark= TxnMark();
  m_set_all= false;
  m_changed.assign(m_changed.size(), false);
  m_ops.clear();
  m_ops_rows= 0;
  m_ops_ins= 0;
}

bool DeltaAppender::logged() const
{
  if (!m_log_ops || !m_use_tmp_table || m_ops_rows != m_row_count)
    return false;
  uint64_t rows= m_direct ? m_ops_ins : m_ops.size();
  return appender_buffered() == rows;
}

bool DeltaAppender::insertion_order_kept() const
{
  return duckdb::Settings::Get<duckdb::PreserveInsertionOrderSetting>(
      *m_con->context);
}

bool DeltaAppender::reusable(TABLE *table, bool use_tmp_table,
                             bool in_place) const
{
  const LEX_CUSTRING &v= table->s->tabledef_version;
  return m_use_tmp_table == use_tmp_table &&
         m_in_place == (use_tmp_table && in_place) && !m_def_version.empty() &&
         (!m_direct || insertion_order_kept()) &&
         m_def_version.size() == v.length &&
         memcmp(m_def_version.data(), v.str, v.length) == 0;
}

int DeltaAppender::append_row_insert(TABLE *table, ulonglong trx_no,
                                     const MY_BITMAP *blob_type_map)
{
  if (m_direct && !m_boundary && m_buffered >= direct_boundary_rows &&
      compute_boundary())
    return HA_DUCKDB_APPEND_ERROR;
  ++m_row_count;
  ++m_buffered;
  m_has_insert= true;
  if (m_use_tmp_table)
  {
    std::string vals;
    char kbuf[64];
    String kstr(kbuf, sizeof(kbuf), &my_charset_bin);
    for (uint i= 0; i < table->s->fields; i++)
    {
      if (!bitmap_is_set(&m_pk_bitmap, i))
        continue;
      table->field[i]->val_str(&kstr);
      vals+= '\0';
      vals.append(kstr.ptr(), kstr.length());
      if ((int) i == m_lit_pk_field)
        m_lit_keys.emplace_back(kstr.ptr(), kstr.length());
    }
    if (m_log_ops)
    {
      m_ops.push_back(ApplyOp{false, false, vals});
      m_ops_rows++;
      m_ops_ins++;
    }
    note_key(std::move(vals), false);
  }

  try
  {
    m_appender->BeginRow();

    duckdb::DataChunk &chunk= AppenderAccess::get_chunk(*m_appender);
    duckdb::idx_t &column= AppenderAccess::get_column(*m_appender);
    const duckdb::idx_t row= chunk.size();
    const bool planned= m_append_plan.size() == table->s->fields;
    for (uint i= 0; i < table->s->fields; i++)
    {
      Field *field= table->field[i];
      AppendKind kind= planned ? m_append_plan[i] : AppendKind::GENERIC;
      if (kind != AppendKind::GENERIC)
      {
        duckdb::Vector &vec= chunk.data[i];
        if (field->is_real_null())
        {
          duckdb::FlatVector::SetNull(vec, row, true);
          column= i + 1;
          continue;
        }
        if (append_fast(field, kind, blob_type_map, vec, row))
        {
          column= i + 1;
          continue;
        }
      }
      column= i;
      int ret= append_mysql_field(field, blob_type_map);
      if (ret)
        return HA_DUCKDB_APPEND_ERROR;
    }

    if (m_use_tmp_table && !m_direct)
    {
      m_appender->Append<int64_t>(0);
      m_appender->Append<int64_t>(m_row_count);
      m_appender->Append<int64_t>(trx_no);
    }

    m_appender->EndRow();
    ++m_pushed;

    if (!m_use_tmp_table && bg_handoff())
    {
      my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_APPEND_ERROR,
               m_bg_error.c_str(), "DuckDB Appender");
      return HA_DUCKDB_APPEND_ERROR;
    }
  }
  catch (std::exception &ex)
  {
    sql_print_error("DuckDB: Appender error: %s", ex.what());
    my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_APPEND_ERROR, ex.what(), "DuckDB Appender");
    return HA_DUCKDB_APPEND_ERROR;
  }

  return 0;
}

bool DeltaAppender::bg_handoff()
{
  auto *coll= AppenderAccess::get_collection(*m_appender);
  if (!coll || coll->Count() < bg_flush_rows)
    return false;
  if (bg_join())
    return true;
  if (!m_spare)
    m_spare= std::make_unique<duckdb::Appender>(
        *m_con, duckdb::Identifier(m_schema_name),
        duckdb::Identifier(m_table_name));
  m_appender.swap(m_spare);
  duckdb::Appender *full= m_spare.get();
  m_bg= std::thread([this, full]() {
    try
    {
      flush_appender(*full);
    }
    catch (std::exception &ex)
    {
      m_bg_error= ex.what();
      m_bg_failed= true;
    }
  });
  return false;
}

void DeltaAppender::flush_appender(duckdb::Appender &app)
{
  AppenderAccess::flush_chunk(app);
  auto *coll= AppenderAccess::get_collection(app);
  if (!coll || coll->Count() == 0)
    return;
  auto &context= *m_con->context;
  bool done= false;
  try
  {
    context.RunFunctionInTransaction([&]() {
      auto entry= myduck::find_table_entry(context, m_schema_name, m_table_name);
      if (!entry || entry->type != duckdb::CatalogType::TABLE_ENTRY)
        return;
      auto *table= dynamic_cast<duckdb::DuckTableEntry *>(entry.get());
      if (!table)
        return;
      auto &columns= table->GetColumns();
      if (columns.LogicalColumnCount() != columns.PhysicalColumnCount() ||
          table->GetTypes() != coll->Types())
        return;
      auto &attached= table->GetStorage().GetAttached();
      if (attached.IsReadOnly())
        return;
      duckdb::MetaTransaction::Get(context).ModifyDatabase(
          attached, duckdb::DatabaseModificationType::INSERT_DATA);
      auto binder= duckdb::Binder::CreateBinder(context);
      auto constraints= binder->BindConstraints(*table);
      table->GetStorage().LocalAppend(*table, context, *coll, constraints,
                                      nullptr);
      done= true;
    });
  }
  catch (std::exception &ex)
  {
    duckdb::ErrorData err(ex);
    err.Throw("Failed to append: ");
  }
  if (done)
    coll->Reset();
  else
    app.Flush();
}

bool DeltaAppender::bg_join()
{
  if (m_bg.joinable())
  {
    m_bg.join();
    if (m_bg_failed)
      sql_print_error("DuckDB: Appender error: %s", m_bg_error.c_str());
  }
  if (!m_bg_failed)
    return false;
  m_last_error= m_bg_error;
  return true;
}

int DeltaAppender::append_row_update(TABLE *table, ulonglong trx_no,
                                     const uchar *old_row)
{
  m_has_update= true;
  if (m_in_place && old_row)
  {
    my_ptrdiff_t diff= old_row - table->record[0];
    for (uint i= 0; i < table->s->fields && i < m_changed.size(); i++)
    {
      Field *f= table->field[i];
      bool null_now= f->is_null();
      bool changed= null_now != f->is_null_in_record(old_row) ||
                    (!null_now && f->cmp_binary(f->ptr, f->ptr + diff));
      if (!changed)
        continue;
      if (bitmap_is_set(&m_pk_bitmap, i))
        m_set_all= true;
      else
        m_changed[i]= true;
    }
  }
  else if (m_in_place)
    m_set_all= true;
  m_in_update= true;
  bool failed= append_row_delete(table, trx_no, old_row) ||
               append_row_insert(table, trx_no, nullptr);
  m_in_update= false;
  if (failed)
    return HA_DUCKDB_APPEND_ERROR;
  if (m_log_ops && !m_ops.empty())
    m_ops.back().upd= true;
  return 0;
}

int DeltaAppender::append_row_delete(TABLE *table, ulonglong trx_no,
                                     const uchar *old_row)
{
  if (!m_use_tmp_table)
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_APPEND_ERROR,
             "Delete requires a mixed batch", "DuckDB Appender");
    return HA_DUCKDB_APPEND_ERROR;
  }

  ++m_row_count;
  m_has_delete= true;
  std::string key= m_schema_name + '\0' + m_table_name;
  std::string vals;

  try
  {
    if (!m_direct)
      m_appender->BeginRow();

    for (uint i= 0; i < table->s->fields; i++)
    {
      Field *field= table->field[i];

      if (bitmap_is_set(&m_pk_bitmap, field->field_index))
      {
        int ret= 0;
        char kbuf[64];
        String kstr(kbuf, sizeof(kbuf), &my_charset_bin);
        if (!old_row)
        {
          if (!m_direct)
            ret= append_mysql_field(field);
          field->val_str(&kstr);
        }
        else
        {
          uchar *saved_ptr= field->ptr;
          field->ptr=
              const_cast<uchar *>(old_row + field->offset(table->record[0]));
          if (!m_direct)
            ret= append_mysql_field(field);
          field->val_str(&kstr);
          field->ptr= saved_ptr;
        }
        key+= '\0';
        key.append(kstr.ptr(), kstr.length());
        vals+= '\0';
        vals.append(kstr.ptr(), kstr.length());
        if ((int) field->field_index == m_lit_pk_field)
          m_lit_keys.emplace_back(kstr.ptr(), kstr.length());
        if (ret)
          return HA_DUCKDB_APPEND_ERROR;
      }
      else if (!m_direct)
      {
        m_appender->Append(duckdb::Value(duckdb::LogicalType::SQLNULL));
      }
    }

    if (!m_direct)
    {
      m_appender->Append<int64_t>(1);
      m_appender->Append<int64_t>(m_row_count);
      m_appender->Append<int64_t>(trx_no);
      m_appender->EndRow();
      ++m_pushed;
    }
    if (m_log_ops)
    {
      m_ops.push_back(ApplyOp{true, false, vals});
      m_ops_rows++;
    }
    note_key(std::move(vals), true);
    m_delete_keys.push_back(std::move(key));
  }
  catch (std::exception &ex)
  {
    sql_print_error("DuckDB: Appender error: %s", ex.what());
    my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_APPEND_ERROR, ex.what(), "DuckDB Appender");
    return HA_DUCKDB_APPEND_ERROR;
  }

  return 0;
}

bool DeltaAppender::Initialize(TABLE *table)
{
  const LEX_CUSTRING &ver= table->s->tabledef_version;
  if (ver.str && ver.length)
    m_def_version.assign(reinterpret_cast<const char *>(ver.str), ver.length);

  if (m_use_tmp_table)
  {
    if (table->s->primary_key == MAX_KEY)
      return true;
    KEY *key_info= table->key_info + table->s->primary_key;
    if (my_bitmap_init(&m_pk_bitmap, nullptr, table->s->fields))
      return true;
    KEY_PART_INFO *key_part= key_info->key_part;
    for (uint i= 0; i < key_info->user_defined_key_parts; i++, key_part++)
    {
      if (i)
        m_pk_list+= ", ";
      m_pk_list+= quote_duckdb_identifier(key_part->field->field_name.str,
                                          key_part->field->field_name.length);
      bitmap_set_bit(&m_pk_bitmap, key_part->field->field_index);
    }
    if (key_info->user_defined_key_parts == 1)
    {
      switch (key_info->key_part->field->real_type())
      {
      case MYSQL_TYPE_TINY:
      case MYSQL_TYPE_SHORT:
      case MYSQL_TYPE_INT24:
      case MYSQL_TYPE_LONG:
      case MYSQL_TYPE_LONGLONG:
        m_lit_pk_field= key_info->key_part->field->field_index;
        m_lit_pk_name.assign(key_info->key_part->field->field_name.str,
                             key_info->key_part->field->field_name.length);
        m_direct= insertion_order_kept();
        break;
      default:
        break;
      }
    }

    for (uint i= 0; i < table->s->fields; i++)
    {
      if (i)
        m_col_list+= ", ";
      m_col_list+= quote_duckdb_identifier(table->field[i]->field_name.str,
                                           table->field[i]->field_name.length);
      if (!strcasecmp(table->field[i]->field_name.str, "rowid"))
        m_direct= false;
      m_field_names.push_back(
          quote_duckdb_identifier(table->field[i]->field_name.str,
                                  table->field[i]->field_name.length));
    }
    m_changed.assign(table->s->fields, false);
    if (m_in_place)
      m_direct= false;
  }

  if (m_use_tmp_table && !m_direct)
  {
    std::string shape;
    for (uint i= 0; i < table->s->fields; i++)
    {
      shape+= table->field[i]->field_name.str;
      shape+= ':';
      shape+= std::to_string((int) table->field[i]->real_type());
      shape+= ':';
      shape+= std::to_string(table->field[i]->field_length);
      shape+= ';';
    }
    std::stringstream hs;
    hs << std::hex << std::hash<std::string>{}(shape);
    m_tmp_table_name= buf_table_name(m_schema_name, m_table_name) + "_" + hs.str();

    std::stringstream ss;
    ss << "CREATE TEMPORARY TABLE IF NOT EXISTS main."
       << quote_duckdb_identifier(m_tmp_table_name) << " AS SELECT *, "
       << "NULL::BOOL AS \"#mdb_delete_flag\", NULL::INT AS \"#mdb_row_no\", "
       << "NULL::INT AS \"#mdb_trx_no\" FROM "
       << quote_duckdb_identifier(m_schema_name) << "."
       << quote_duckdb_identifier(m_table_name) << " LIMIT 0;";

    auto ret= myduck::duckdb_query(*m_con, ss.str());
    if (ret->HasError())
    {
      sql_print_error("DuckDB: DeltaAppender query failed on %s.%s: %s",
                      m_schema_name.c_str(), m_table_name.c_str(),
                      ret->GetError().c_str());
      m_last_error= ret->GetError();
      return true;
    }

    std::string schema_name("main");
    try
    {
      m_appender= std::make_unique<duckdb::Appender>(
          *m_con, duckdb::Identifier(schema_name),
          duckdb::Identifier(m_tmp_table_name));
    }
    catch (std::exception &ex)
    {
      sql_print_error("DuckDB: Appender init error (tmp): %s", ex.what());
      return true;
    }
  }
  else
  {
    try
    {
      m_appender= std::make_unique<duckdb::Appender>(
          *m_con, duckdb::Identifier(m_schema_name),
          duckdb::Identifier(m_table_name));
    }
    catch (std::exception &ex)
    {
      sql_print_error("DuckDB: Appender init error: %s", ex.what());
      return true;
    }
  }

  build_append_plan(table);
  return false;
}

void DeltaAppender::build_append_plan(TABLE *table)
{
  using duckdb::LogicalTypeId;
  const auto &types= m_appender->GetActiveTypes();
  m_append_plan.assign(table->s->fields, AppendKind::GENERIC);
  if (types.size() < table->s->fields)
    return;
  for (uint i= 0; i < table->s->fields; i++)
  {
    Field *field= table->field[i];
    const Type_handler *th= field->type_handler();
    LogicalTypeId id= types[i].id();
    AppendKind kind= AppendKind::GENERIC;
    if (th == &type_handler_stiny && id == LogicalTypeId::TINYINT)
      kind= AppendKind::I8;
    else if (th == &type_handler_utiny && id == LogicalTypeId::UTINYINT)
      kind= AppendKind::U8;
    else if (th == &type_handler_sshort && id == LogicalTypeId::SMALLINT)
      kind= AppendKind::I16;
    else if (th == &type_handler_ushort && id == LogicalTypeId::USMALLINT)
      kind= AppendKind::U16;
    else if (th == &type_handler_sint24 && id == LogicalTypeId::INTEGER)
      kind= AppendKind::I24;
    else if (th == &type_handler_uint24 && id == LogicalTypeId::UINTEGER)
      kind= AppendKind::U24;
    else if (th == &type_handler_slong && id == LogicalTypeId::INTEGER)
      kind= AppendKind::I32;
    else if (th == &type_handler_ulong && id == LogicalTypeId::UINTEGER)
      kind= AppendKind::U32;
    else if (th == &type_handler_slonglong && id == LogicalTypeId::BIGINT)
      kind= AppendKind::I64;
    else if (th == &type_handler_ulonglong && id == LogicalTypeId::UBIGINT)
      kind= AppendKind::U64;
    else if (th == &type_handler_float && id == LogicalTypeId::FLOAT)
      kind= AppendKind::F32;
    else if (th == &type_handler_double && id == LogicalTypeId::DOUBLE)
      kind= AppendKind::F64;
    else if ((th == &type_handler_varchar || th == &type_handler_string) &&
             id == LogicalTypeId::VARCHAR && !is_uuid_field(field) &&
             !field->compression_method() &&
             FieldConvertor::convert_type(field) != "BLOB")
    {
      if (th == &type_handler_varchar)
        kind= AppendKind::VARCHAR_TEXT;
      else if (field->charset()->cset->lengthsp == my_lengthsp_8bit)
        kind= AppendKind::CHAR_TEXT;
    }
    m_append_plan[i]= kind;
  }
}

static size_t trailing_space_len(const uchar *ptr, size_t len)
{
  static const uint64_t spaces= 0x2020202020202020ULL;
  while (len >= 8)
  {
    uint64_t w;
    memcpy(&w, ptr + len - 8, 8);
    if (w != spaces)
      break;
    len-= 8;
  }
  while (len && ptr[len - 1] == 0x20)
    len--;
  return len;
}

bool DeltaAppender::append_fast(const Field *field, AppendKind kind,
                                const MY_BITMAP *blob_type_map,
                                duckdb::Vector &vec, duckdb::idx_t row)
{
  const uchar *ptr= field->ptr;
  switch (kind)
  {
  case AppendKind::I8:
    duckdb::FlatVector::GetDataMutable<int8_t>(vec)[row]= (int8_t) ptr[0];
    return true;
  case AppendKind::U8:
    duckdb::FlatVector::GetDataMutable<uint8_t>(vec)[row]= ptr[0];
    return true;
  case AppendKind::I16:
    duckdb::FlatVector::GetDataMutable<int16_t>(vec)[row]= sint2korr(ptr);
    return true;
  case AppendKind::U16:
    duckdb::FlatVector::GetDataMutable<uint16_t>(vec)[row]= uint2korr(ptr);
    return true;
  case AppendKind::I24:
    duckdb::FlatVector::GetDataMutable<int32_t>(vec)[row]= sint3korr(ptr);
    return true;
  case AppendKind::U24:
    duckdb::FlatVector::GetDataMutable<uint32_t>(vec)[row]= uint3korr(ptr);
    return true;
  case AppendKind::I32:
    duckdb::FlatVector::GetDataMutable<int32_t>(vec)[row]= sint4korr(ptr);
    return true;
  case AppendKind::U32:
    duckdb::FlatVector::GetDataMutable<uint32_t>(vec)[row]= uint4korr(ptr);
    return true;
  case AppendKind::I64:
    duckdb::FlatVector::GetDataMutable<int64_t>(vec)[row]= sint8korr(ptr);
    return true;
  case AppendKind::U64:
    duckdb::FlatVector::GetDataMutable<uint64_t>(vec)[row]= uint8korr(ptr);
    return true;
  case AppendKind::F32: {
    float v;
    float4get(v, ptr);
    duckdb::FlatVector::GetDataMutable<float>(vec)[row]= v;
    return true;
  }
  case AppendKind::F64: {
    double v;
    float8get(v, ptr);
    duckdb::FlatVector::GetDataMutable<double>(vec)[row]= v;
    return true;
  }
  case AppendKind::VARCHAR_TEXT:
  case AppendKind::CHAR_TEXT: {
    if (blob_type_map && bitmap_is_set(blob_type_map, field->field_index))
      return false;
    const char *data;
    size_t len;
    if (kind == AppendKind::VARCHAR_TEXT)
    {
      const Field_varstring *vf= static_cast<const Field_varstring *>(field);
      data= (const char *) vf->get_data();
      len= vf->get_length();
    }
    else
    {
      if (field->get_thd()->variables.sql_mode &
          MODE_PAD_CHAR_TO_FULL_LENGTH)
        return false;
      data= (const char *) ptr;
      len= trailing_space_len(ptr, field->field_length);
    }
    duckdb::FlatVector::GetDataMutable<duckdb::string_t>(vec)[row]=
        duckdb::StringVector::AddStringOrBlob(
            vec, duckdb::string_t(data, (uint32_t) len));
    return true;
  }
  case AppendKind::GENERIC:
    break;
  }
  return false;
}

int DeltaAppender::append_mysql_field(const Field *field_arg,
                                      const MY_BITMAP *blob_type_map)
{
  Field *field= const_cast<Field *>(field_arg);
  auto appender= m_appender.get();

  if (field->is_real_null())
  {
    appender->Append(duckdb::Value(duckdb::LogicalType::SQLNULL));
    return 0;
  }

  enum_field_types type= field->real_type();

  switch (type)
  {
  case MYSQL_TYPE_TINY:
  case MYSQL_TYPE_SHORT:
  case MYSQL_TYPE_INT24:
  case MYSQL_TYPE_LONG: {
    longlong value= field->val_int();
    appender->Append<int64_t>(value);
    break;
  }
  case MYSQL_TYPE_LONGLONG: {
    longlong value= field->val_int();
    if (field->is_unsigned())
      appender->Append<uint64_t>(value);
    else
      appender->Append<int64_t>(value);
    break;
  }
  case MYSQL_TYPE_FLOAT: {
    float value= static_cast<float>(field->val_real());
    appender->Append<float>(value);
    break;
  }
  case MYSQL_TYPE_DOUBLE: {
    double value= field->val_real();
    appender->Append<double>(value);
    break;
  }
  case MYSQL_TYPE_NEWDECIMAL: {
    my_decimal value;
    Field_new_decimal *decimal_field= static_cast<Field_new_decimal *>(field);
    uint precision_val= decimal_field->precision;
    uint8 dec= decimal_field->dec;

    if (precision_val <= 38)
    {
      decimal_field->val_decimal(&value);
      if (value.intg + value.frac > (int) precision_val ||
          value.frac > (int) dec)
      {
        my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_APPEND_ERROR, "Append DECIMAL field failed", "DuckDB Appender");
        return HA_DUCKDB_APPEND_ERROR;
      }

      if (precision_val <= duckdb::Decimal::MAX_WIDTH_INT16)
        appender->Append(duckdb::Value::DECIMAL(
            get_duckdb_decimal<int16_t>(value, dec), precision_val, dec));
      else if (precision_val <= duckdb::Decimal::MAX_WIDTH_INT32)
        appender->Append(duckdb::Value::DECIMAL(
            get_duckdb_decimal<int32_t>(value, dec), precision_val, dec));
      else if (precision_val <= duckdb::Decimal::MAX_WIDTH_INT64)
        appender->Append(duckdb::Value::DECIMAL(
            get_duckdb_decimal<int64_t>(value, dec), precision_val, dec));
      else
        appender->Append(duckdb::Value::DECIMAL(
            get_duckdb_decimal<duckdb::hugeint_t>(value, dec), precision_val,
            dec));
    }
    else if (myduck::use_double_for_decimal)
    {
      double dval= decimal_field->val_real();
      appender->Append<double>(dval);
    }
    else
    {
      /* Append as decimal(38, dec) — truncate intg to fit */
      decimal_field->val_decimal(&value);
      int real_intg= my_decimal_actual_intg(&value);
      if (real_intg + (int) dec > 38)
      {
        my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_APPEND_ERROR,
                 "Decimal value out of range for DECIMAL(38,...)", "DuckDB Appender");
        return HA_DUCKDB_APPEND_ERROR;
      }
      appender->Append(duckdb::Value::DECIMAL(
          get_duckdb_decimal<duckdb::hugeint_t>(value, dec), 38, dec));
    }
    break;
  }
  case MYSQL_TYPE_DATE:
  case MYSQL_TYPE_NEWDATE: {
    MYSQL_TIME tm;
    field->get_date(&tm, date_mode_t(0));
    long date=
        calc_daynr(tm.year, tm.month, tm.day) - myduck::days_at_timestart;
    appender->Append<duckdb::date_t>(static_cast<duckdb::date_t>(date));
    break;
  }
  case MYSQL_TYPE_DATETIME:
  case MYSQL_TYPE_DATETIME2: {
    MYSQL_TIME tm;
    field->get_date(&tm, date_mode_t(0));
    /* Compute microseconds since Unix epoch directly, supporting
       dates before 1970 (which TIME_to_gmt_sec cannot handle). */
    long days= calc_daynr(tm.year, tm.month, tm.day) - calc_daynr(1970, 1, 1);
    longlong secs=
        days * 86400LL + tm.hour * 3600LL + tm.minute * 60LL + tm.second;
    appender->Append<duckdb::timestamp_t>(
        static_cast<duckdb::timestamp_t>(secs * 1000000LL + tm.second_part));
    break;
  }
  case MYSQL_TYPE_YEAR: {
    longlong value= field->val_int();
    appender->Append<int64_t>(value);
    break;
  }
  case MYSQL_TYPE_TIME:
  case MYSQL_TYPE_TIME2: {
    MYSQL_TIME tm;
    field->get_date(&tm, date_mode_t(0));
    int64_t micros=
        (tm.hour * 3600LL + tm.minute * 60LL + tm.second) * 1000000LL +
        tm.second_part;
    if (tm.neg)
      micros= -micros;
    appender->Append<duckdb::dtime_t>(static_cast<duckdb::dtime_t>(micros));
    break;
  }
  case MYSQL_TYPE_TIMESTAMP:
  case MYSQL_TYPE_TIMESTAMP2: {
    /* The column is TIMESTAMPTZ: append the instant, not the session
       wall-clock time. */
    appender->Append<duckdb::timestamp_t>(
        duckdb::timestamp_t(myduck::get_timestamp_epoch_us(field)));
    break;
  }
  case MYSQL_TYPE_SET:
  case MYSQL_TYPE_ENUM:
  case MYSQL_TYPE_BIT:
  case MYSQL_TYPE_GEOMETRY:
  case MYSQL_TYPE_VARCHAR:
  case MYSQL_TYPE_STRING:
  case MYSQL_TYPE_TINY_BLOB:
  case MYSQL_TYPE_BLOB:
  case MYSQL_TYPE_MEDIUM_BLOB:
  case MYSQL_TYPE_LONG_BLOB: {
    char buf[128];
    String tmp(buf, sizeof(buf), &my_charset_bin);
    field->val_str(&tmp);

    if (is_uuid_field(field))
    {
      appender->Append(
          duckdb::Value::UUID(std::string(tmp.ptr(), tmp.length())));
      break;
    }

    bool is_blob= false;
    if (blob_type_map != nullptr)
      is_blob= bitmap_is_set(blob_type_map, field->field_index);
    else
      is_blob= (FieldConvertor::convert_type(field) == "BLOB");

    if (is_blob)
    {
      auto value= duckdb::Value::BLOB((duckdb::const_data_ptr_t) tmp.ptr(),
                                      tmp.length());
      appender->Append(value);
    }
    else
    {
      appender->Append<duckdb::string_t>(
          duckdb::string_t(tmp.ptr(), tmp.length()));
    }
    break;
  }
  default:
    return HA_DUCKDB_APPEND_ERROR;
  }
  return 0;
}

bool DeltaAppender::field_value(Field *field, const duckdb::LogicalType &type,
                                duckdb::Value &out)
{
  if (field->is_real_null())
  {
    out= duckdb::Value(type);
    return true;
  }
  switch (field->real_type())
  {
  case MYSQL_TYPE_TINY:
  case MYSQL_TYPE_SHORT:
  case MYSQL_TYPE_INT24:
  case MYSQL_TYPE_LONG:
  case MYSQL_TYPE_YEAR:
    out= duckdb::Value::BIGINT(field->val_int());
    break;
  case MYSQL_TYPE_LONGLONG:
    if (field->is_unsigned())
      out= duckdb::Value::UBIGINT((uint64_t) field->val_int());
    else
      out= duckdb::Value::BIGINT(field->val_int());
    break;
  case MYSQL_TYPE_FLOAT:
    out= duckdb::Value::FLOAT(static_cast<float>(field->val_real()));
    break;
  case MYSQL_TYPE_DOUBLE:
    out= duckdb::Value::DOUBLE(field->val_real());
    break;
  case MYSQL_TYPE_NEWDECIMAL: {
    my_decimal value;
    Field_new_decimal *df= static_cast<Field_new_decimal *>(field);
    uint precision= df->precision;
    uint8 dec= df->dec;
    if (precision <= 38)
    {
      df->val_decimal(&value);
      if (value.intg + value.frac > (int) precision || value.frac > (int) dec)
        return false;
      if (precision <= duckdb::Decimal::MAX_WIDTH_INT16)
        out= duckdb::Value::DECIMAL(get_duckdb_decimal<int16_t>(value, dec),
                                    precision, dec);
      else if (precision <= duckdb::Decimal::MAX_WIDTH_INT32)
        out= duckdb::Value::DECIMAL(get_duckdb_decimal<int32_t>(value, dec),
                                    precision, dec);
      else if (precision <= duckdb::Decimal::MAX_WIDTH_INT64)
        out= duckdb::Value::DECIMAL(get_duckdb_decimal<int64_t>(value, dec),
                                    precision, dec);
      else
        out= duckdb::Value::DECIMAL(
            get_duckdb_decimal<duckdb::hugeint_t>(value, dec), precision, dec);
    }
    else if (myduck::use_double_for_decimal)
      out= duckdb::Value::DOUBLE(df->val_real());
    else
    {
      df->val_decimal(&value);
      if (my_decimal_actual_intg(&value) + (int) dec > 38)
        return false;
      out= duckdb::Value::DECIMAL(
          get_duckdb_decimal<duckdb::hugeint_t>(value, dec), 38, dec);
    }
    break;
  }
  case MYSQL_TYPE_DATE:
  case MYSQL_TYPE_NEWDATE: {
    MYSQL_TIME tm;
    field->get_date(&tm, date_mode_t(0));
    out= duckdb::Value::DATE(static_cast<duckdb::date_t>(
        calc_daynr(tm.year, tm.month, tm.day) - myduck::days_at_timestart));
    break;
  }
  case MYSQL_TYPE_DATETIME:
  case MYSQL_TYPE_DATETIME2: {
    MYSQL_TIME tm;
    field->get_date(&tm, date_mode_t(0));
    long days= calc_daynr(tm.year, tm.month, tm.day) - calc_daynr(1970, 1, 1);
    longlong secs=
        days * 86400LL + tm.hour * 3600LL + tm.minute * 60LL + tm.second;
    out= duckdb::Value::TIMESTAMP(
        static_cast<duckdb::timestamp_t>(secs * 1000000LL + tm.second_part));
    break;
  }
  case MYSQL_TYPE_TIMESTAMP:
  case MYSQL_TYPE_TIMESTAMP2:
    out= duckdb::Value::TIMESTAMPTZ(
        duckdb::timestamp_tz_t(myduck::get_timestamp_epoch_us(field)));
    break;
  case MYSQL_TYPE_TIME:
  case MYSQL_TYPE_TIME2: {
    MYSQL_TIME tm;
    field->get_date(&tm, date_mode_t(0));
    int64_t micros=
        (tm.hour * 3600LL + tm.minute * 60LL + tm.second) * 1000000LL +
        tm.second_part;
    out= duckdb::Value::TIME(duckdb::dtime_t(tm.neg ? -micros : micros));
    break;
  }
  case MYSQL_TYPE_SET:
  case MYSQL_TYPE_ENUM:
  case MYSQL_TYPE_BIT:
  case MYSQL_TYPE_GEOMETRY:
  case MYSQL_TYPE_VARCHAR:
  case MYSQL_TYPE_STRING:
  case MYSQL_TYPE_TINY_BLOB:
  case MYSQL_TYPE_BLOB:
  case MYSQL_TYPE_MEDIUM_BLOB:
  case MYSQL_TYPE_LONG_BLOB: {
    char buf[128];
    String tmp(buf, sizeof(buf), &my_charset_bin);
    field->val_str(&tmp);
    if (is_uuid_field(field))
      out= duckdb::Value::UUID(std::string(tmp.ptr(), tmp.length()));
    else if (FieldConvertor::convert_type(field) == "BLOB")
      out= duckdb::Value::BLOB((duckdb::const_data_ptr_t) tmp.ptr(),
                               tmp.length());
    else
      out= duckdb::Value(std::string(tmp.ptr(), tmp.length()));
    break;
  }
  default:
    return false;
  }
  if (out.type() != type)
    out= out.DefaultCastAs(type);
  return true;
}

static void appendLatestRowsQuery(std::stringstream &ss,
                                  const std::string &select_list,
                                  const std::string &pk_list,
                                  const std::string &table_name)
{
  ss << "SELECT " << select_list << " FROM main."
     << quote_duckdb_identifier(table_name)
     << " QUALIFY ROW_NUMBER() OVER (PARTITION BY " << pk_list
     << " ORDER BY \"#mdb_row_no\" DESC) = 1 AND NOT "
        "\"#mdb_delete_flag\"";
}

void DeltaAppender::generateQuery(std::stringstream &ss, bool delete_flag)
{
  ss.str("");

  if (!delete_flag)
  {
    ss << "INSERT INTO " << quote_duckdb_identifier(m_schema_name) << "."
       << quote_duckdb_identifier(m_table_name) << " ";
    if (m_simple)
      ss << "SELECT " << m_col_list << " FROM main."
         << quote_duckdb_identifier(m_tmp_table_name)
         << " WHERE NOT \"#mdb_delete_flag\"";
    else
      appendLatestRowsQuery(ss, m_col_list, m_pk_list, m_tmp_table_name);
    ss << ";";
  }
  else if (m_lit_pk_field >= 0 && !m_lit_keys.empty() &&
           m_lit_keys.size() <= 10000)
  {
    std::vector<std::string> keys(m_lit_keys);
    std::sort(keys.begin(), keys.end());
    keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
    ss << "DELETE FROM " << quote_duckdb_identifier(m_schema_name) << "."
       << quote_duckdb_identifier(m_table_name) << " WHERE " << m_pk_list
       << " IN (";
    for (size_t i= 0; i < keys.size(); i++)
      ss << (i ? "," : "") << keys[i];
    ss << ");";
  }
  else
  {
    ss << "DELETE FROM " << quote_duckdb_identifier(m_schema_name) << "."
       << quote_duckdb_identifier(m_table_name) << " WHERE (" << m_pk_list
       << ") IN (SELECT " << m_pk_list << " FROM main."
       << quote_duckdb_identifier(m_tmp_table_name) << " GROUP BY "
       << m_pk_list << ");";
  }
}

int DeltaAppender::delete_keys_by_index(const std::vector<std::string> &keys,
                                        int64_t *count)
{
  if (m_lit_pk_field < 0 || keys.empty() || has_local_rows())
    return -1;
  auto &context= *m_con->context;
  int rc= -1;
  int64_t deleted= 0;
  try
  {
    context.RunFunctionInTransaction([&]() {
      auto entry= myduck::find_table_entry(context, m_schema_name, m_table_name);
      if (!entry || entry->type != duckdb::CatalogType::TABLE_ENTRY)
        return;
      auto *table= dynamic_cast<duckdb::DuckTableEntry *>(entry.get());
      if (!table || !table->ColumnExists(duckdb::Identifier(m_lit_pk_name)))
        return;
      for (auto &constraint : table->GetConstraints())
        if (constraint->type == duckdb::ConstraintType::UNIQUE ||
            constraint->type == duckdb::ConstraintType::FOREIGN_KEY)
          return;
      auto &col= table->GetColumn(duckdb::Identifier(m_lit_pk_name));
      if (col.Generated())
        return;
      duckdb::column_t pk= col.StorageOid();
      auto &storage= table->GetStorage();
      auto &info= *storage.GetDataTableInfo();

      duckdb::vector<duckdb::unique_ptr<duckdb::BoundConstraint>> none;
      auto del= storage.InitializeDelete(*table, context, none);
      duckdb::unique_ptr<duckdb::StorageLockKey> vacuum_lock;
      if (storage.GetAttached().GetVacuumRebuildIndexThreshold() > 0)
        vacuum_lock= duckdb::DuckTransactionManager::Get(storage.GetAttached())
                         .SharedVacuumLock();
      info.BindIndexes(context, duckdb::ART::TYPE_NAME);

      const duckdb::LogicalType &key_type= col.Type();
      bool is_unsigned;
      switch (key_type.id())
      {
      case duckdb::LogicalTypeId::TINYINT:
      case duckdb::LogicalTypeId::SMALLINT:
      case duckdb::LogicalTypeId::INTEGER:
      case duckdb::LogicalTypeId::BIGINT:
        is_unsigned= false;
        break;
      case duckdb::LogicalTypeId::UTINYINT:
      case duckdb::LogicalTypeId::USMALLINT:
      case duckdb::LogicalTypeId::UINTEGER:
      case duckdb::LogicalTypeId::UBIGINT:
        is_unsigned= true;
        break;
      default:
        return;
      }
      std::vector<duckdb::Value> values;
      std::unordered_set<int64_t> wanted;
      values.reserve(keys.size());
      for (auto &k : keys)
      {
        char *end= nullptr;
        errno= 0;
        int64_t bits= is_unsigned
                          ? (int64_t) strtoull(k.c_str(), &end, 10)
                          : (int64_t) strtoll(k.c_str(), &end, 10);
        if (errno || end == k.c_str() || *end || (is_unsigned && k[0] == '-'))
          return;
        uint64_t ubits= (uint64_t) bits;
        switch (key_type.id())
        {
        case duckdb::LogicalTypeId::TINYINT:
          if (bits < INT8_MIN || bits > INT8_MAX)
            return;
          values.push_back(duckdb::Value::TINYINT((int8_t) bits));
          break;
        case duckdb::LogicalTypeId::SMALLINT:
          if (bits < INT16_MIN || bits > INT16_MAX)
            return;
          values.push_back(duckdb::Value::SMALLINT((int16_t) bits));
          break;
        case duckdb::LogicalTypeId::INTEGER:
          if (bits < INT32_MIN || bits > INT32_MAX)
            return;
          values.push_back(duckdb::Value::INTEGER((int32_t) bits));
          break;
        case duckdb::LogicalTypeId::BIGINT:
          values.push_back(duckdb::Value::BIGINT(bits));
          break;
        case duckdb::LogicalTypeId::UTINYINT:
          if (ubits > UINT8_MAX)
            return;
          values.push_back(duckdb::Value::UTINYINT((uint8_t) ubits));
          break;
        case duckdb::LogicalTypeId::USMALLINT:
          if (ubits > UINT16_MAX)
            return;
          values.push_back(duckdb::Value::USMALLINT((uint16_t) ubits));
          break;
        case duckdb::LogicalTypeId::UINTEGER:
          if (ubits > UINT32_MAX)
            return;
          values.push_back(duckdb::Value::UINTEGER((uint32_t) ubits));
          break;
        default:
          values.push_back(duckdb::Value::UBIGINT(ubits));
          break;
        }
        wanted.insert(bits);
      }

      duckdb::set<duckdb::row_t> row_ids;
      bool scanned= false;
      for (auto ie : info.GetIndexes().IndexEntries())
      {
        if (ie->GetBindState() != duckdb::IndexBindState::BOUND)
          continue;
        auto handle= ie->GetReadHandle<duckdb::BoundIndex>();
        const duckdb::BoundIndex &index= *handle.operator->();
        if (index.GetIndexType() != duckdb::ART::TYPE_NAME)
          continue;
        auto &art= index.Cast<duckdb::ART>();
        if (art.unbound_expressions.size() != 1 ||
            art.GetColumnIds().size() != 1 || art.GetColumnIds()[0] != pk)
          continue;
        std::vector<const duckdb::ART *> arts{&art};
        for (auto type : {duckdb::IndexDeltaType::DELETED_ROWS_IN_USE,
                          duckdb::IndexDeltaType::ADDED_DATA_DURING_CHECKPOINT})
        {
          auto delta= handle.FindDelta(type);
          if (delta)
            arts.push_back(&delta->Cast<duckdb::ART>());
        }
        for (auto *a : arts)
          if (a->types.size() != 1 ||
              a->types[0] != values[0].type().InternalType())
            return;
        ArtSearchEqual search= art_search_equal();
        duckdb::ArenaAllocator arena(duckdb::Allocator::Get(art.db));
        for (auto &v : values)
        {
          for (auto *a : arts)
          {
            auto key= duckdb::ARTKey::CreateKey(arena, v, a->storage_version);
            duckdb::annotated_lock_guard<duckdb::annotated_mutex> l(
                ArtAccess::index_lock(*a));
            if (!(a->*search)(key, duckdb::NumericLimits<duckdb::idx_t>::Maximum(),
                              row_ids))
              return;
          }
          arena.Reset();
        }
        scanned= true;
        break;
      }
      if (!scanned)
        return;

      duckdb::MetaTransaction::Get(context).ModifyDatabase(
          storage.GetAttached(), duckdb::DatabaseModificationType::DELETE_DATA);
      auto &transaction=
          duckdb::DuckTransaction::Get(context, storage.GetAttached());
      std::vector<duckdb::row_t> ids(row_ids.begin(), row_ids.end());
      duckdb::vector<duckdb::StorageIndex> cols;
      cols.emplace_back(pk);
      cols.emplace_back(duckdb::COLUMN_IDENTIFIER_ROW_ID);
      duckdb::DataChunk chunk;
      chunk.Initialize(duckdb::Allocator::Get(context),
                       duckdb::vector<duckdb::LogicalType>{
                           col.Type(), duckdb::LogicalType::ROW_TYPE});
      duckdb::Vector del_ids(duckdb::LogicalType::ROW_TYPE);
      auto *del_data=
          duckdb::FlatVector::GetDataMutable<duckdb::row_t>(del_ids);
      for (size_t off= 0; off < ids.size(); off+= STANDARD_VECTOR_SIZE)
      {
        duckdb::idx_t n= std::min<size_t>(STANDARD_VECTOR_SIZE,
                                          ids.size() - off);
        duckdb::Vector rv(duckdb::LogicalType::ROW_TYPE);
        std::copy(ids.begin() + off, ids.begin() + off + n,
                  duckdb::FlatVector::GetDataMutable<duckdb::row_t>(rv));
        duckdb::ColumnFetchState fs;
        chunk.Reset();
        storage.Fetch(transaction, chunk, cols, rv, n, fs);
        duckdb::idx_t m= 0;
        chunk.data[0].Flatten(chunk.size());
        auto &kv= chunk.data[0];
        auto *fetched= duckdb::FlatVector::GetData<duckdb::row_t>(
            chunk.data[1]);
        for (duckdb::idx_t i= 0; i < chunk.size(); i++)
        {
          int64_t bits;
          switch (key_type.id())
          {
          case duckdb::LogicalTypeId::TINYINT:
            bits= duckdb::FlatVector::GetData<int8_t>(kv)[i];
            break;
          case duckdb::LogicalTypeId::SMALLINT:
            bits= duckdb::FlatVector::GetData<int16_t>(kv)[i];
            break;
          case duckdb::LogicalTypeId::INTEGER:
            bits= duckdb::FlatVector::GetData<int32_t>(kv)[i];
            break;
          case duckdb::LogicalTypeId::BIGINT:
            bits= duckdb::FlatVector::GetData<int64_t>(kv)[i];
            break;
          case duckdb::LogicalTypeId::UTINYINT:
            bits= duckdb::FlatVector::GetData<uint8_t>(kv)[i];
            break;
          case duckdb::LogicalTypeId::USMALLINT:
            bits= duckdb::FlatVector::GetData<uint16_t>(kv)[i];
            break;
          case duckdb::LogicalTypeId::UINTEGER:
            bits= duckdb::FlatVector::GetData<uint32_t>(kv)[i];
            break;
          default:
            bits= (int64_t) duckdb::FlatVector::GetData<uint64_t>(kv)[i];
            break;
          }
          if (duckdb::FlatVector::Validity(kv).RowIsValid(i) &&
              wanted.count(bits))
            del_data[m++]= fetched[i];
        }
        deleted+= storage.Delete(*del, context, *table, del_ids, m);
      }
      rc= 0;
    });
  }
  catch (std::exception &ex)
  {
    m_last_error= duckdb::ErrorData(ex).Message();
    sql_print_error("DuckDB: DeltaAppender key delete failed on %s.%s: %s",
                    m_schema_name.c_str(), m_table_name.c_str(),
                    m_last_error.c_str());
    return 1;
  }
  if (rc == 0 && count)
    *count+= deleted;
  return rc;
}

bool DeltaAppender::delete_key_chunks(const std::vector<std::string> &keys,
                                      const std::string &cond, int64_t *count)
{
  if (cond.empty())
  {
    int rc= delete_keys_by_index(keys, count);
    if (rc >= 0)
      return rc != 0;
  }
  const size_t chunk= 10000;
  for (size_t i= 0; i < keys.size(); i+= chunk)
  {
    std::string sql= "DELETE FROM " + quote_duckdb_identifier(m_schema_name) +
                     "." + quote_duckdb_identifier(m_table_name) + " WHERE " +
                     m_pk_list + " IN (";
    size_t end= std::min(keys.size(), i + chunk);
    for (size_t j= i; j < end; j++)
    {
      if (j > i)
        sql+= ',';
      sql+= keys[j];
    }
    sql+= ")" + cond;
    int64_t n= 0;
    if (run_query(sql, count ? &n : nullptr))
      return true;
    if (count)
      *count+= n;
  }
  return false;
}

bool DeltaAppender::filter_buffered(const std::vector<std::string> &drop,
                                    const std::vector<std::string> &keep)
{
  if (m_lit_pk_field < 0 || !m_appender || appender_buffered() != m_buffered)
    return false;
  if (AppenderAccess::get_column(*m_appender) != 0)
    return false;
  auto &types= m_appender->GetActiveTypes();
  if ((size_t) m_lit_pk_field >= types.size())
    return false;
  bool is_unsigned= types[m_lit_pk_field].id() == duckdb::LogicalTypeId::UBIGINT;
  auto parse= [&](const std::string &k, int64_t &out) {
    char *end= nullptr;
    errno= 0;
    out= is_unsigned ? (int64_t) strtoull(k.c_str(), &end, 10)
                     : (int64_t) strtoll(k.c_str(), &end, 10);
    return !errno && end != k.c_str() && !*end;
  };
  std::unordered_set<int64_t> dropset;
  std::unordered_map<int64_t, uint64_t> last;
  for (auto &k : drop)
  {
    int64_t v;
    if (!parse(k, v))
      return false;
    dropset.insert(v);
  }
  for (auto &k : keep)
  {
    int64_t v;
    if (!parse(k, v))
      return false;
    last.emplace(v, 0);
  }
  duckdb::DataChunk &chunk= AppenderAccess::get_chunk(*m_appender);
  auto &coll_ptr= AppenderAccess::collection_ref(*m_appender);
  uint64_t idx= 0;
  auto scan= [&](duckdb::DataChunk &c, bool mark) -> bool {
    auto &v= c.data[m_lit_pk_field];
    v.Flatten(c.size());
    for (duckdb::idx_t r= 0; r < c.size(); r++, idx++)
    {
      int64_t key;
      if (!read_int_key(v, r, key))
        return false;
      auto it= last.find(key);
      if (it != last.end())
        it->second= idx;
    }
    return true;
  };
  if (coll_ptr)
    for (auto &c : coll_ptr->Chunks())
      if (!scan(c, false))
        return false;
  if (chunk.size() && !scan(chunk, false))
    return false;
  auto out= duckdb::make_uniq<duckdb::ColumnDataCollection>(
      duckdb::Allocator::DefaultAllocator(), types);
  idx= 0;
  auto keep_rows= [&](duckdb::DataChunk &c) {
    auto &v= c.data[m_lit_pk_field];
    v.Flatten(c.size());
    duckdb::SelectionVector sel(c.size());
    duckdb::idx_t n= 0;
    for (duckdb::idx_t r= 0; r < c.size(); r++, idx++)
    {
      int64_t key;
      read_int_key(v, r, key);
      if (dropset.count(key))
        continue;
      auto it= last.find(key);
      if (it != last.end() && it->second != idx)
        continue;
      sel.set_index(n++, r);
    }
    if (n == c.size())
      out->Append(c);
    else if (n)
    {
      c.Slice(sel, n);
      out->Append(c);
    }
  };
  if (coll_ptr)
    for (auto &c : coll_ptr->Chunks())
      keep_rows(c);
  if (chunk.size())
    keep_rows(chunk);
  chunk.Reset();
  coll_ptr= std::move(out);
  return true;
}

bool DeltaAppender::flush_direct(bool idempotent_flag, uint64_t &missing_rows)
{
  std::vector<std::string> keys, drop, keep;
  keys.reserve(m_key_state.size());
  for (auto &kv : m_key_state)
  {
    std::string lit= kv.first.substr(1);
    if (kv.second.last_del && kv.second.n_ins)
      drop.push_back(lit);
    else if (!kv.second.last_del && kv.second.n_ins > 1)
      keep.push_back(lit);
    keys.push_back(std::move(lit));
  }

  if (!keep.empty() && !insertion_order_kept())
  {
    m_last_error= "preserve_insertion_order was turned off during a direct "
                  "apply cycle";
    sql_print_error("DuckDB: DeltaAppender cannot order repeated keys on "
                    "%s.%s: %s",
                    m_schema_name.c_str(), m_table_name.c_str(),
                    m_last_error.c_str());
    return true;
  }

  bool fresh_boundary= !m_boundary;
  if (!m_simple && !m_boundary && compute_boundary())
    return true;
  std::string b= std::to_string(m_boundary);
  bool no_local_rows= fresh_boundary &&
                      m_boundary == duckdb::MAX_ROW_ID;
  int64_t deleted= 0;
  if ((m_has_delete || idempotent_flag) &&
      delete_key_chunks(keys,
                        m_boundary && !no_local_rows ? " AND rowid < " + b : "",
                        &deleted))
    return true;
  bool filtered= (!drop.empty() || !keep.empty()) &&
                 filter_buffered(drop, keep);
  m_appender->Flush();
  if (filtered)
  {
    if (m_has_delete && m_expected_deletes > 0 && deleted < m_expected_deletes)
      missing_rows= static_cast<uint64_t>(m_expected_deletes - deleted);
    return false;
  }
  if (delete_key_chunks(drop, " AND rowid >= " + b, nullptr))
    return true;
  if (!keep.empty())
  {
    std::string qt= quote_duckdb_identifier(m_schema_name) + "." +
                    quote_duckdb_identifier(m_table_name);
    std::string list;
    for (size_t i= 0; i < keep.size(); i++)
    {
      if (i)
        list+= ',';
      list+= keep[i];
    }
    std::string sql= "DELETE FROM " + qt + " WHERE " + m_pk_list + " IN (" +
                     list + ") AND rowid >= " + b +
                     " AND rowid NOT IN (SELECT max(rowid) FROM " + qt +
                     " WHERE " + m_pk_list + " IN (" + list +
                     ") AND rowid >= " + b + " GROUP BY " + m_pk_list + ")";
    if (run_query(sql))
      return true;
  }

  if (m_has_delete && m_expected_deletes > 0 && deleted < m_expected_deletes)
    missing_rows= static_cast<uint64_t>(m_expected_deletes - deleted);
  return false;
}

bool DeltaAppender::flush_in_place(uint64_t &missing_rows)
{
  std::string target= quote_duckdb_identifier(m_schema_name) + "." +
                      quote_duckdb_identifier(m_table_name);
  std::string buf= "main." + quote_duckdb_identifier(m_tmp_table_name);
  std::vector<std::string> pk, rest;
  for (size_t i= 0; i < m_field_names.size(); i++)
  {
    if (bitmap_is_set(&m_pk_bitmap, (uint) i))
      pk.push_back(m_field_names[i]);
    else if (m_set_all || m_changed[i])
      rest.push_back(m_field_names[i]);
  }
  uint64_t n_upd= 0, n_del= 0, n_ins= 0;
  for (auto &kv : m_key_state)
  {
    if (kv.second.first_del)
      (kv.second.last_del ? n_del : n_upd)++;
    else if (!kv.second.last_del)
      n_ins++;
  }

  std::string upd_src, del_keys, ins_src;
  const std::string pk_in= "(" + m_pk_list + ") IN (SELECT " + m_pk_list +
                           " FROM " + buf + " WHERE ";
  const std::string pk_not_in= "(" + m_pk_list + ") NOT IN (SELECT " +
                               m_pk_list + " FROM " + buf + " WHERE ";
  if (m_simple)
  {
    upd_src= "SELECT * FROM " + buf + " WHERE NOT \"#mdb_delete_flag\"";
    if (n_del || n_ins)
      upd_src+= " AND " + pk_in + "\"#mdb_delete_flag\")";
    del_keys= "SELECT " + m_pk_list + " FROM " + buf +
              " WHERE \"#mdb_delete_flag\"";
    if (n_upd)
      del_keys+= " AND " + pk_not_in + "NOT \"#mdb_delete_flag\")";
    ins_src= "SELECT " + m_col_list + " FROM " + buf +
             " WHERE NOT \"#mdb_delete_flag\"";
    if (n_upd)
      ins_src+= " AND " + pk_not_in + "\"#mdb_delete_flag\")";
  }
  else
  {
    std::string keys= "SELECT " + m_pk_list +
                      ", arg_min(\"#mdb_delete_flag\", \"#mdb_row_no\") AS "
                      "\"#mdb_first_del\", arg_max(\"#mdb_delete_flag\", "
                      "\"#mdb_row_no\") AS \"#mdb_last_del\", "
                      "max(\"#mdb_row_no\") AS \"#mdb_last_row\" FROM " +
                      buf + " GROUP BY " + m_pk_list;
    std::string join;
    for (size_t i= 0; i < pk.size(); i++)
      join+= "b." + pk[i] + " = k." + pk[i] + " AND ";
    std::string latest= "SELECT b.* FROM " + buf + " b JOIN (" + keys +
                        ") k ON " + join +
                        "b.\"#mdb_row_no\" = k.\"#mdb_last_row\" WHERE ";
    upd_src= latest + "k.\"#mdb_first_del\" AND NOT k.\"#mdb_last_del\"";
    del_keys= "SELECT " + m_pk_list + " FROM (" + keys +
              ") WHERE \"#mdb_first_del\" AND \"#mdb_last_del\"";
    ins_src= "SELECT " + m_col_list + " FROM (" + latest +
             "NOT k.\"#mdb_first_del\" AND NOT k.\"#mdb_last_del\")";
  }

  int64_t updated= 0, deleted= 0;
  if (n_upd && !rest.empty())
  {
    std::string sql= "UPDATE " + target + " SET ";
    for (size_t i= 0; i < rest.size(); i++)
      sql+= (i ? ", " : "") + rest[i] + " = \"#mdb_d\"." + rest[i];
    sql+= " FROM (" + upd_src + ") \"#mdb_d\" WHERE ";
    for (size_t i= 0; i < pk.size(); i++)
      sql+= (i ? " AND " : "") + target + "." + pk[i] + " = \"#mdb_d\"." +
             pk[i];
    if (run_query(sql, &updated))
      return true;
  }
  else if (n_upd)
    updated= (int64_t) n_upd;
  if (n_del && run_query("DELETE FROM " + target + " WHERE (" + m_pk_list +
                             ") IN (" + del_keys + ")",
                         &deleted))
    return true;
  if (n_ins && run_query("INSERT INTO " + target + " " + ins_src))
    return true;
  if (m_expected_deletes > 0 && updated + deleted < m_expected_deletes)
    missing_rows= static_cast<uint64_t>(m_expected_deletes - updated - deleted);
  return false;
}

bool DeltaAppender::flush(bool idempotent_flag, uint64_t &missing_rows)
{
  missing_rows= 0;
  if (bg_join())
    return true;
  if (!m_row_count)
    return false;

  if (m_direct)
  {
    if (flush_direct(idempotent_flag, missing_rows))
      return true;
    reset_cycle();
    return false;
  }

  if (m_use_tmp_table)
    m_appender->Flush();
  else
    flush_appender(*m_appender);
  if (m_use_tmp_table && m_in_place && m_has_delete && !idempotent_flag)
  {
    if (flush_in_place(missing_rows))
      return true;
    if (run_query("DELETE FROM main." +
                  quote_duckdb_identifier(m_tmp_table_name)))
      return true;
  }
  else if (m_use_tmp_table)
  {
    std::stringstream ss;

    if (m_has_delete || idempotent_flag)
    {
      generateQuery(ss, true);
      int64_t deleted= 0;
      if (run_query(ss.str(), &deleted))
        return true;
      if (m_has_delete && m_expected_deletes > 0 &&
          deleted < m_expected_deletes)
        missing_rows= static_cast<uint64_t>(m_expected_deletes - deleted);
    }

    if (m_has_insert)
    {
      generateQuery(ss, false);
      if (run_query(ss.str()))
        return true;
    }

    if (run_query("DELETE FROM main." +
                  quote_duckdb_identifier(m_tmp_table_name)))
      return true;
  }

  reset_cycle();
  return false;
}

void DeltaAppender::discard()
{
  bg_join();
  m_bg_failed= false;
  m_bg_error.clear();
  if (m_spare)
    m_spare->Clear();
  if (m_appender)
    m_appender->Clear();
  reset_cycle();
}

ApplyCfg::ApplyCfg()= default;
ApplyCfg::~ApplyCfg()= default;

std::unique_ptr<duckdb::DataChunk> ApplyCfg::pool_get() const
{
  std::lock_guard<std::mutex> lk(pool_mtx);
  if (pool.empty())
    return nullptr;
  auto c= std::move(pool.back());
  pool.pop_back();
  return c;
}

void ApplyCfg::pool_put(std::unique_ptr<duckdb::DataChunk> chunk) const
{
  chunk->Reset();
  std::lock_guard<std::mutex> lk(pool_mtx);
  if (pool.size() < 256)
    pool.push_back(std::move(chunk));
}

ApplyPart::ApplyPart()= default;
ApplyPart::ApplyPart(ApplyPart &&)= default;
ApplyPart &ApplyPart::operator=(ApplyPart &&)= default;
ApplyPart::~ApplyPart()= default;

bool DeltaAppender::take_txn(ApplyPart &out)
{
  if (!logged() || !m_appender)
    return true;
  if (!m_cfg)
  {
    auto cfg= std::make_shared<ApplyCfg>();
    cfg->schema= m_schema_name;
    cfg->table= m_table_name;
    cfg->def_version= m_def_version;
    cfg->tmp_table= m_tmp_table_name;
    cfg->pk_list= m_pk_list;
    cfg->col_list= m_col_list;
    cfg->lit_pk_name= m_lit_pk_name;
    cfg->lit_pk_field= m_lit_pk_field;
    cfg->use_tmp_table= m_use_tmp_table;
    cfg->direct= m_direct;
    m_cfg= std::move(cfg);
  }
  out.cfg= m_cfg;
  out.ops= std::move(m_ops);
  duckdb::DataChunk &chunk= AppenderAccess::get_chunk(*m_appender);
  auto *coll= AppenderAccess::get_collection(*m_appender);
  if (AppenderAccess::get_column(*m_appender) != 0)
    return true;
  if ((!coll || !coll->Count()) && chunk.size())
  {
    auto fresh= m_cfg->pool_get();
    if (!fresh)
    {
      fresh= std::make_unique<duckdb::DataChunk>();
      fresh->Initialize(duckdb::Allocator::DefaultAllocator(),
                        m_appender->GetActiveTypes());
    }
    out.chunk= std::make_unique<duckdb::DataChunk>();
    out.chunk->Move(chunk);
    chunk.Move(*fresh);
  }
  else if ((coll && coll->Count()) || chunk.size())
  {
    out.rows= std::make_unique<duckdb::ColumnDataCollection>(
        duckdb::Allocator::DefaultAllocator(), m_appender->GetActiveTypes());
    if (coll)
      for (auto &c : coll->Chunks())
        out.rows->Append(c);
    if (chunk.size())
      out.rows->Append(chunk);
  }
  m_appender->Clear();
  reset_cycle();
  return false;
}

bool DeltaAppender::same_cfg(const ApplyCfg &cfg) const
{
  return m_use_tmp_table == cfg.use_tmp_table && m_direct == cfg.direct &&
         m_def_version == cfg.def_version && m_tmp_table_name == cfg.tmp_table &&
         m_pk_list == cfg.pk_list && m_col_list == cfg.col_list;
}

bool DeltaAppender::init_like(const ApplyCfg &cfg)
{
  m_def_version= cfg.def_version;
  m_tmp_table_name= cfg.tmp_table;
  m_pk_list= cfg.pk_list;
  m_col_list= cfg.col_list;
  m_lit_pk_name= cfg.lit_pk_name;
  m_lit_pk_field= cfg.lit_pk_field;
  m_direct= cfg.direct;
  try
  {
    if (m_use_tmp_table && !m_direct)
    {
      std::stringstream ss;
      ss << "CREATE TEMPORARY TABLE IF NOT EXISTS main."
         << quote_duckdb_identifier(m_tmp_table_name) << " AS SELECT *, "
         << "NULL::BOOL AS \"#mdb_delete_flag\", NULL::INT AS \"#mdb_row_no\", "
         << "NULL::INT AS \"#mdb_trx_no\" FROM "
         << quote_duckdb_identifier(m_schema_name) << "."
         << quote_duckdb_identifier(m_table_name) << " LIMIT 0;";
      if (run_query(ss.str()))
        return true;
      std::string schema_name("main");
      m_appender= std::make_unique<duckdb::Appender>(
          *m_con, duckdb::Identifier(schema_name),
          duckdb::Identifier(m_tmp_table_name));
    }
    else
      m_appender= std::make_unique<duckdb::Appender>(
          *m_con, duckdb::Identifier(m_schema_name),
          duckdb::Identifier(m_table_name));
  }
  catch (std::exception &ex)
  {
    m_last_error= duckdb::ErrorData(ex).Message();
    sql_print_error("DuckDB: Appender init error: %s", m_last_error.c_str());
    return true;
  }
  return false;
}

bool DeltaAppender::replay(ApplyPart &part)
{
  uint64_t base= m_row_count;
  try
  {
    for (auto &op : part.ops)
    {
      if (op.upd)
        m_has_update= true;
      if (op.del)
      {
        ++m_row_count;
        m_has_delete= true;
        if (m_lit_pk_field >= 0)
          m_lit_keys.emplace_back(op.vals, 1);
        m_delete_keys.push_back(m_schema_name + '\0' + m_table_name + op.vals);
        note_key(std::move(op.vals), true);
        continue;
      }
      if (m_direct && !m_boundary && m_buffered >= direct_boundary_rows &&
          compute_boundary())
        return true;
      ++m_row_count;
      ++m_buffered;
      m_has_insert= true;
      if (m_use_tmp_table)
      {
        if (m_lit_pk_field >= 0)
          m_lit_keys.emplace_back(op.vals, 1);
        note_key(std::move(op.vals), false);
      }
    }
    auto add= [&](duckdb::DataChunk &c) {
      if (m_use_tmp_table && !m_direct && base && c.ColumnCount() >= 2)
      {
        auto &v= c.data[c.ColumnCount() - 2];
        v.Flatten(c.size());
        auto *no= duckdb::FlatVector::GetDataMutable<int32_t>(v);
        for (duckdb::idx_t i= 0; i < c.size(); i++)
          no[i]+= (int32_t) base;
      }
      m_appender->AppendDataChunk(c);
      m_pushed+= c.size();
    };
    if (part.chunk)
    {
      add(*part.chunk);
      part.cfg->pool_put(std::move(part.chunk));
    }
    if (part.rows)
      for (auto &c : part.rows->Chunks())
        add(c);
  }
  catch (std::exception &ex)
  {
    m_last_error= duckdb::ErrorData(ex).Message();
    sql_print_error("DuckDB: replay into the apply group failed on %s.%s: %s",
                    m_schema_name.c_str(), m_table_name.c_str(),
                    m_last_error.c_str());
    return true;
  }
  return false;
}

void DeltaAppender::cleanup()
{
  if (m_use_tmp_table)
  {
    my_bitmap_free(&m_pk_bitmap);
  }
}

void DeltaAppenders::delete_appender(std::string &db, std::string &tb)
{
  auto key= std::make_pair(db, tb);
  auto it= m_append_infos.find(key);
  if (it == m_append_infos.end())
    return;
  it->second->discard();
  m_append_infos.erase(it);
  m_epoch= next_epoch();
}

void DeltaAppenders::collect_delete_keys(std::vector<std::string> &keys)
{
  for (auto &pair : m_append_infos)
  {
    const auto &k= pair.second->delete_keys();
    keys.insert(keys.end(), k.begin(), k.end());
  }
}

void DeltaAppenders::collect_gtid_pos_tables(std::vector<std::string> &tables)
{
  static const std::string prefix("gtid_slave_pos");
  for (auto &pair : m_append_infos)
  {
    const std::string &db= pair.first.first;
    const std::string &tb= pair.first.second;
    if (db == "mysql" && tb.compare(0, prefix.size(), prefix) == 0)
      tables.push_back(tb);
  }
}

void DeltaAppenders::discard_all()
{
  for (auto &pair : m_append_infos)
    pair.second->discard();
  m_append_infos.clear();
  m_epoch= next_epoch();
}

void DeltaAppenders::txn_mark_all()
{
  for (auto &pair : m_append_infos)
    pair.second->txn_mark();
}

bool DeltaAppenders::txn_touched() const
{
  for (auto &pair : m_append_infos)
    if (pair.second->txn_touched())
      return true;
  return false;
}

bool DeltaAppenders::txn_rollback_all()
{
  for (auto &pair : m_append_infos)
    if (pair.second->txn_rollback())
      return true;
  return false;
}

bool DeltaAppenders::flush_all(bool idempotent_flag, std::string &error_msg,
                               uint64_t *missing_rows)
{
  try
  {
    for (auto &pair : m_append_infos)
    {
      uint64_t missing= 0;
      bool failed= pair.second->flush(idempotent_flag, missing);
      if (missing)
      {
        sql_print_warning("DuckDB: %llu row(s) to update or delete were not "
                          "found in %s.%s",
                          (unsigned long long) missing,
                          pair.first.first.c_str(), pair.first.second.c_str());
        if (missing_rows)
          *missing_rows+= missing;
      }
      if (failed)
      {
        error_msg= "DeltaAppender flush failed: " + pair.second->last_error();
        sql_print_error("DuckDB: DeltaAppender flush failed for %s.%s",
                        pair.first.first.c_str(), pair.first.second.c_str());
        return true;
      }
    }
  }
  catch (std::exception &ex)
  {
    error_msg= ex.what();
    sql_print_error("DuckDB: DeltaAppender flush error: %s",
                    error_msg.c_str());
    return true;
  }
  if (m_append_infos.size() > max_kept_appenders)
  {
    m_append_infos.clear();
    m_epoch= next_epoch();
  }
  return false;
}

DeltaAppender *DeltaAppenders::find_appender(const std::string &db,
                                             const std::string &tb)
{
  auto it= m_append_infos.find(std::make_pair(db, tb));
  return it == m_append_infos.end() ? nullptr : it->second.get();
}

void DeltaAppenders::set_log_ops(bool on)
{
  if (m_log_ops == on)
    return;
  m_log_ops= on;
  for (auto &pair : m_append_infos)
    pair.second->set_log_ops(on);
}

bool DeltaAppenders::all_logged() const
{
  for (auto &pair : m_append_infos)
    if (!pair.second->idle() && !pair.second->logged())
      return false;
  return true;
}

bool DeltaAppenders::ops_over(size_t n) const
{
  for (auto &pair : m_append_infos)
    if (pair.second->logged_ops() >= n)
      return true;
  return false;
}

bool DeltaAppenders::any_pending() const
{
  for (auto &pair : m_append_infos)
    if (!pair.second->idle())
      return true;
  return false;
}

bool DeltaAppenders::take_txn(std::vector<ApplyPart> &parts)
{
  for (auto &pair : m_append_infos)
  {
    if (pair.second->idle())
      continue;
    parts.emplace_back();
    if (pair.second->take_txn(parts.back()))
      return true;
  }
  return false;
}

DeltaAppender *DeltaAppenders::get_appender_like(const ApplyCfg &cfg)
{
  auto key= std::make_pair(cfg.schema, cfg.table);
  auto it= m_append_infos.find(key);
  if (it != m_append_infos.end())
  {
    if (it->second->same_cfg(cfg))
      return it->second.get();
    if (!it->second->idle())
      return nullptr;
    it->second->discard();
    m_append_infos.erase(it);
    m_epoch= next_epoch();
  }
  auto appender= std::make_unique<DeltaAppender>(m_con, cfg.schema, cfg.table,
                                                 cfg.use_tmp_table);
  if (appender->init_like(cfg))
    return nullptr;
  auto *raw= appender.get();
  m_append_infos[key]= std::move(appender);
  return raw;
}

DeltaAppender *DeltaAppenders::get_appender(std::string &db, std::string &tb,
                                            bool insert_only, TABLE *table,
                                            bool in_place)
{
  auto key= std::make_pair(db, tb);
  auto it= m_append_infos.find(key);
  if (it != m_append_infos.end())
  {
    if (!it->second->idle() ||
        it->second->reusable(table, !insert_only, in_place))
      return it->second.get();
    it->second->discard();
    m_append_infos.erase(it);
    m_epoch= next_epoch();
  }

  auto appender=
      std::make_unique<DeltaAppender>(m_con, db, tb, !insert_only, in_place);
  try
  {
    if (appender->Initialize(table))
      return nullptr;
  }
  catch (std::exception &ex)
  {
    sql_print_error("DuckDB: DeltaAppender init error: %s", ex.what());
    return nullptr;
  }

  auto *raw= appender.get();
  raw->set_log_ops(m_log_ops);
  m_append_infos[key]= std::move(appender);
  return raw;
}
