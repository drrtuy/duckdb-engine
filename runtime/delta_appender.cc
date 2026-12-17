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
// The stage counters live with the two halves of a commit's stage work; this file only adds to
// them, at the places where a stage row or a target row actually moves.
#include "duckdb_context.h"
#include "dt_stage.h"
#include "dt_stage_rows.h"
#include "dt_experiments.h"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <atomic>
#include <map>
#include <mutex>
#include <unordered_map>
#include <string_view>
#include <vector>
#include "duckdb_query.h"
#include "duckdb_config.h"
#include "ddl_convertor.h"
#include "duckdb_timezone.h"
#include "duckdb_handler_errors.h"
#include "my_decimal.h"

#include "duckdb/common/hugeint.hpp"
#include "duckdb/common/types/decimal.hpp"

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

int DeltaAppender::append_row_insert(TABLE *table, ulonglong trx_no,
                                     const MY_BITMAP *blob_type_map)
{
  ++m_row_count;
  m_has_insert= true;

  try
  {
    m_appender->BeginRow();

    for (uint i= 0; i < table->s->fields; i++)
    {
      int ret= append_mysql_field(table->field[i], blob_type_map);
      if (ret)
        return HA_DUCKDB_APPEND_ERROR;
    }

    if (m_use_tmp_table)
    {
      m_appender->Append<int64_t>(0);
      m_appender->Append<int64_t>(m_stage ? myduck::CdcStage::NextRow() : m_row_count);
      m_appender->Append<int64_t>(trx_no);
    }

    m_appender->EndRow();
  }
  catch (std::exception &ex)
  {
    sql_print_error("DuckDB: Appender error: %s", ex.what());
    my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_APPEND_ERROR, ex.what(), "DuckDB Appender");
    return HA_DUCKDB_APPEND_ERROR;
  }

  return 0;
}

int DeltaAppender::append_row_update(TABLE *table, ulonglong trx_no,
                                     const uchar *old_row)
{
  m_has_update= true;
  bool key_changed= !old_row || !m_use_tmp_table;
  for (uint i= 0; !key_changed && i < table->s->fields; i++)
  {
    Field *field= table->field[i];
    if (bitmap_is_set(&m_pk_bitmap, field->field_index) &&
        (field->is_null_in_record(old_row) != field->is_null() ||
         field->cmp_binary(field->ptr, old_row + field->offset(table->record[0]))))
      key_changed= true;
  }
  if (key_changed && append_row_delete(table, trx_no, old_row))
    return HA_DUCKDB_APPEND_ERROR;
  return append_row_insert(table, trx_no, nullptr) ? HA_DUCKDB_APPEND_ERROR : 0;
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

  try
  {
    m_appender->BeginRow();

    for (uint i= 0; i < table->s->fields; i++)
    {
      Field *field= table->field[i];

      if (bitmap_is_set(&m_pk_bitmap, field->field_index))
      {
        int ret= 0;
        if (!old_row)
        {
          ret= append_mysql_field(field);
        }
        else
        {
          uchar *saved_ptr= field->ptr;
          field->ptr=
              const_cast<uchar *>(old_row + field->offset(table->record[0]));
          ret= append_mysql_field(field);
          field->ptr= saved_ptr;
        }
        if (ret)
          return HA_DUCKDB_APPEND_ERROR;
      }
      else
      {
        m_appender->Append(duckdb::Value(duckdb::LogicalType::SQLNULL));
      }
    }

    if (m_use_tmp_table)
    {
      m_appender->Append<int64_t>(1);
      m_appender->Append<int64_t>(m_stage ? myduck::CdcStage::NextRow() : m_row_count);
      m_appender->Append<int64_t>(trx_no);
    }

    m_appender->EndRow();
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
  if (m_use_tmp_table)
  {
    m_stage= myduck::CdcStage::Active();
    if (m_stage)
    {
      m_stage_generation= myduck::CdcStage::Generation();
      m_tmp_table_name= myduck::CdcStage::TableName(
          m_schema_name, m_table_name, m_stage_generation,
          myduck::CdcStage::Worker());
      std::stringstream ss;
      ss << "CREATE TABLE IF NOT EXISTS cdc_stage.main."
         << quote_duckdb_identifier(m_tmp_table_name)
         << " AS SELECT *, FALSE AS \"#mdb_delete_flag\", "
            "CAST(0 AS BIGINT) AS \"#mdb_row_no\", "
            "CAST(0 AS BIGINT) AS \"#mdb_trx_no\" FROM "
         << quote_duckdb_identifier(m_schema_name) << "."
         << quote_duckdb_identifier(m_table_name) << " LIMIT 0;";
      auto ret= myduck::duckdb_query(*m_con, ss.str());
      if (ret->HasError())
      {
        sql_print_error("DuckDB: stage table error: %s",
                        ret->GetError().c_str());
        return true;
      }
      try
      {
        m_appender= std::make_unique<duckdb::Appender>(
            *m_con, duckdb::Identifier("cdc_stage"), duckdb::Identifier("main"),
            duckdb::Identifier(m_tmp_table_name));
      }
      catch (std::exception &ex)
      {
        sql_print_error("DuckDB: Appender init error (stage): %s", ex.what());
        return true;
      }
    }
    else
    {
    m_tmp_table_name= buf_table_name(m_schema_name, m_table_name);

    std::stringstream ss;
    ss << "CREATE TEMPORARY TABLE IF NOT EXISTS main."
       << quote_duckdb_identifier(m_tmp_table_name)
       << " AS SELECT *, NULL::BOOL AS \"#mdb_delete_flag\","
          " NULL::INT AS \"#mdb_row_no\", NULL::INT AS \"#mdb_trx_no\" FROM "
       << quote_duckdb_identifier(m_schema_name) << "."
       << quote_duckdb_identifier(m_table_name) << " LIMIT 0;";

    auto ret= myduck::duckdb_query(*m_con, ss.str());
    if (ret->HasError())
      return true;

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

    for (uint i= 0; i < table->s->fields; i++)
    {
      if (i)
        m_col_list+= ", ";
      m_col_list+= quote_duckdb_identifier(table->field[i]->field_name.str,
                                           table->field[i]->field_name.length);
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
  ss << "USE " << quote_duckdb_identifier(m_schema_name) << "; ";

  if (!delete_flag)
  {
    ss << "INSERT INTO " << quote_duckdb_identifier(m_schema_name) << "."
       << quote_duckdb_identifier(m_table_name) << " ";
    appendLatestRowsQuery(ss, m_col_list, m_pk_list, m_tmp_table_name);
    ss << ";";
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

bool DeltaAppender::flush(bool idempotent_flag)
{
  m_appender->Flush();

  if (m_stage)
  {
    myduck::CdcStage::Register(m_stage_generation, m_schema_name, m_table_name,
                               m_tmp_table_name,
                               m_pk_list, m_col_list);
    return false;
  }

  if (m_use_tmp_table)
  {
    std::stringstream ss;

    if (m_has_delete || m_has_update || idempotent_flag)
    {
      generateQuery(ss, true);
      auto ret= myduck::duckdb_query(*m_con, ss.str());
      if (ret->HasError())
        return true;
    }

    if (m_has_insert)
    {
      generateQuery(ss, false);
      auto ret= myduck::duckdb_query(*m_con, ss.str());
      if (ret->HasError())
        return true;
    }

    ss.str("");
    ss << "DROP TABLE main." << quote_duckdb_identifier(m_tmp_table_name);
    auto ret= myduck::duckdb_query(*m_con, ss.str());
    if (ret->HasError())
      return true;
  }

  return false;
}

void DeltaAppender::discard()
{
  if (m_appender)
    m_appender->Clear();
}

void DeltaAppender::cleanup()
{
  if (m_use_tmp_table)
  {
    my_bitmap_free(&m_pk_bitmap);
    if (m_stage)
      return;
    std::stringstream ss;
    ss << "DROP TABLE IF EXISTS main." << quote_duckdb_identifier(m_tmp_table_name)
       << ";";
    myduck::duckdb_query(*m_con, ss.str());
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
}

void DeltaAppenders::discard_all()
{
  for (auto &pair : m_append_infos)
    pair.second->discard();
  m_append_infos.clear();
}

bool DeltaAppenders::flush_all(bool idempotent_flag, std::string &error_msg)
{
  try
  {
    for (auto &pair : m_append_infos)
    {
      if (pair.second->flush(idempotent_flag))
      {
        error_msg= "DeltaAppender flush failed";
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
  m_append_infos.clear();
  return false;
}

DeltaAppender *DeltaAppenders::get_appender(std::string &db, std::string &tb,
                                            bool insert_only, TABLE *table)
{
  auto key= std::make_pair(db, tb);
  auto it= m_append_infos.find(key);
  if (it != m_append_infos.end())
    return it->second.get();

  auto appender= std::make_unique<DeltaAppender>(
      m_con, db, tb, !insert_only || myduck::CdcStage::Active());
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
  m_append_infos[key]= std::move(appender);
  return raw;
}

namespace myduck
{
namespace
{
struct StageTarget
{
  std::string pk_list;
  std::string col_list;
  std::vector<std::string> tables;
  std::vector<std::shared_ptr<StageRows>> rows;
};
struct MergeTarget
{
  std::string pk_list;
  std::string col_list;
  std::vector<std::pair<uint64_t, std::string>> tables;
  std::vector<std::shared_ptr<StageRows>> rows;
};
using StageTargets= std::map<std::pair<std::string, std::string>, StageTarget>;
thread_local bool stage_active= false;
// Stage rows already reported to the stage counter by this worker. The counter is per merge
// generation, and a worker stages its rows table by table, so what a registration adds is what
// this worker staged since the previous one.
thread_local uint64_t stage_rows_reported= 0;
thread_local unsigned stage_worker= 0;
thread_local uint64_t stage_generation= 0;
thread_local uint64_t stage_row= 0;
thread_local bool stage_merge= false;
thread_local uint64_t stage_merge_first= 0;
thread_local uint64_t stage_merge_last= 0;
std::mutex stage_mutex;
std::map<uint64_t, StageTargets> stage_targets;
std::mutex keys_table_mutex;
struct KeysCacheEntry
{
  std::string name;
  uint32_t uses= 0;
};
std::map<std::string, KeysCacheEntry> keys_table_cache;
struct Retention
{
  bool active= false;
  bool broken= false;
  std::pair<std::string, std::string> target;
  std::string keys_table;
  bool filled= false;
  std::string pk_list;
  uint64_t rows= 0;
  uint64_t held= 0;
  uint64_t held_bytes= 0;
  std::map<std::string, uint64_t> table_bytes;
  std::vector<std::string> created;
};
uint64_t RetainMaxBytes()
{
#ifdef DUCKDB_CDC_TEST_HOOKS
  if (const char *value= std::getenv("DUCKDB_CDC_TEST_RETAIN_MAX_BYTES"))
    return std::strtoull(value, nullptr, 10);
#endif
  return uint64_t(1) << 30;
}
uint64_t RetainMaxRows()
{
#ifdef DUCKDB_CDC_TEST_HOOKS
  if (const char *value= std::getenv("DUCKDB_CDC_TEST_RETAIN_MAX_ROWS"))
    return std::strtoull(value, nullptr, 10);
#endif
  return 20000000;
}
std::mutex retain_mutex;
Retention retention;

bool SameName(const std::string &left, const std::string &right)
{
  return left.size() == right.size() &&
         std::equal(left.begin(), left.end(), right.begin(),
                    [](char a, char b) { return std::tolower(static_cast<unsigned char>(a)) ==
                                                std::tolower(static_cast<unsigned char>(b)); });
}

void RetainStageKeys(const std::pair<std::string, std::string> &target,
                     const std::vector<std::string> &stages, const std::string &pk_list)
{
  std::lock_guard<std::mutex> guard(retain_mutex);
  if (!retention.active || retention.broken || stages.empty() ||
      !SameName(target.first, retention.target.first) || !SameName(target.second, retention.target.second))
    return;
  auto connection= DuckdbManager::CreateConnection();
  if (!connection)
  {
    retention.broken= true;
    return;
  }
  const std::string keys=
      "cdc_stage.main." + quote_duckdb_identifier(retention.keys_table);
  if (!retention.filled)
  {
    auto created= myduck::duckdb_query(
        *connection, "CREATE TABLE IF NOT EXISTS " + keys + " AS SELECT " + pk_list +
                         " FROM cdc_stage.main." + quote_duckdb_identifier(stages.front()) +
                         " LIMIT 0");
    if (created->HasError())
    {
      retention.broken= true;
      return;
    }
    retention.filled= true;
    retention.pk_list= pk_list;
    retention.created.push_back(retention.keys_table);
  }
  for (const auto &stage : stages)
  {
    auto added= myduck::duckdb_query(
        *connection, "INSERT INTO " + keys + " SELECT DISTINCT " + pk_list +
                         " FROM cdc_stage.main." + quote_duckdb_identifier(stage));
    if (added->HasError())
    {
      retention.broken= true;
      return;
    }
    if (auto chunk= added->Fetch())
      if (chunk->size() == 1)
      {
        const uint64_t count= chunk->GetValue(0, 0).GetValue<int64_t>();
        retention.rows+= count;
        retention.held+= count;
      }
    auto sized= myduck::duckdb_query(
        *connection, "SELECT coalesce(sum(octet_length(CAST(ROW(" + pk_list + ") AS VARCHAR))), 0) FROM (SELECT DISTINCT " +
                         pk_list + " FROM cdc_stage.main." + quote_duckdb_identifier(stage) + ")");
    if (sized->HasError())
    {
      retention.broken= true;
      return;
    }
    if (auto chunk= sized->Fetch())
      if (chunk->size() == 1)
      {
        const uint64_t bytes= chunk->GetValue(0, 0).GetValue<int64_t>();
        retention.table_bytes[retention.keys_table]+= bytes;
        retention.held_bytes+= bytes;
      }
    if (retention.held > RetainMaxRows() || retention.held_bytes > RetainMaxBytes())
    {
      retention.broken= true;
      sql_print_warning("DuckDB CDC: online compaction of %s.%s is abandoned, more than %llu changed keys or "
                        "%llu bytes of keys were kept during the copy",
                        retention.target.first.c_str(), retention.target.second.c_str(),
                        static_cast<unsigned long long>(RetainMaxRows()),
                        static_cast<unsigned long long>(RetainMaxBytes()));
      return;
    }
  }
}

bool DropStageTables(duckdb::Connection &connection,
                     const std::vector<std::string> &names, std::string &error)
{
  if (!names.empty())
  {
    cdc_stage_counters.stage_clear_calls.fetch_add(1, std::memory_order_relaxed);
    cdc_stage_counters.stage_clear_tables_seen.fetch_add(names.size(), std::memory_order_relaxed);
  }
  if (myduck::CdcExpStageClearBatch() && names.size() > 1 && !connection.HasActiveTransaction())
  {
    std::string script= "BEGIN;";
    for (const auto &name : names)
      script+= " DROP TABLE IF EXISTS cdc_stage.main." + quote_duckdb_identifier(name) + ";";
    script+= " COMMIT;";
    auto dropped= myduck::duckdb_query(connection, script);
    if (!dropped->HasError())
    {
      cdc_stage_counters.stage_clear_batch_runs.fetch_add(1, std::memory_order_relaxed);
      cdc_stage_counters.stage_clear_batch_tables.fetch_add(names.size(), std::memory_order_relaxed);
      return false;
    }
    if (connection.HasActiveTransaction())
      myduck::duckdb_query(connection, "ROLLBACK");
  }
  bool failed= false;
  for (const auto &name : names)
  {
    auto dropped= myduck::duckdb_query(
        connection,
        "DROP TABLE IF EXISTS cdc_stage.main." + quote_duckdb_identifier(name));
    if (dropped->HasError() && !failed)
    {
      error= dropped->GetError();
      failed= true;
    }
  }
  return failed;
}
}

void CdcStage::SetWorker(bool active, unsigned worker, uint64_t base,
                         uint64_t generation)
{
  stage_active= active;
  stage_worker= worker;
  stage_generation= generation;
  stage_row= base;
  stage_rows_reported= 0;
}

bool CdcStage::Active() { return stage_active; }
uint64_t CdcStage::NextRow() { return ++stage_row; }
unsigned CdcStage::Worker() { return stage_worker; }
uint64_t CdcStage::Generation() { return stage_generation; }

void CdcStage::RequestMerge(uint64_t first, uint64_t last)
{
  stage_merge= true;
  stage_merge_first= first;
  stage_merge_last= last;
}

bool CdcStage::TakeMerge(uint64_t &first, uint64_t &last)
{
  bool pending= stage_merge;
  first= stage_merge_first;
  last= stage_merge_last;
  stage_merge= false;
  return pending;
}

void CdcStage::Register(uint64_t generation, const std::string &schema,
                        const std::string &table,
                        const std::string &stage_table,
                        const std::string &pk_list,
                        const std::string &col_list)
{
  std::lock_guard<std::mutex> guard(stage_mutex);
  auto &target= stage_targets[generation][{schema, table}];
  target.pk_list= pk_list;
  target.col_list= col_list;
  for (const auto &present : target.tables)
    if (present == stage_table)
      return;
  target.tables.push_back(stage_table);
  // The rows this worker wrote into the stage since its previous registration. stage_row is the
  // number of the last stage row this worker took, and the base is where it started, so the
  // difference is the row count without a counter on the row path.
  const uint64_t base= (uint64_t(stage_worker) + 1) << 40;
  const uint64_t staged= stage_row > base + stage_rows_reported ? stage_row - base - stage_rows_reported : 0;
  stage_rows_reported+= staged;
  cdc_stage_counters.StageRows(generation, staged);
}

void CdcStage::RegisterRows(uint64_t generation, const std::string &schema,
                            const std::string &table, const std::string &pk_list,
                            const std::string &col_list, std::shared_ptr<StageRows> rows)
{
  std::lock_guard<std::mutex> guard(stage_mutex);
  auto &target= stage_targets[generation][{schema, table}];
  target.pk_list= pk_list;
  target.col_list= col_list;
  target.rows.push_back(std::move(rows));
}

static std::atomic<uint64_t> stage_keys_counter{0};

static void GatherRows(duckdb::DataChunk &out, duckdb::DataChunk &source, const std::vector<duckdb::idx_t> &columns,
                       const duckdb::vector<duckdb::LogicalType> &types, const std::vector<duckdb::sel_t> &rows)
{
  out.Initialize(duckdb::Allocator::DefaultAllocator(), types);
  duckdb::SelectionVector selection(const_cast<duckdb::sel_t *>(rows.data()), rows.size());
  for (size_t j= 0; j < columns.size(); ++j)
    duckdb::VectorOperations::Copy(source.data[columns[j]], out.data[j], selection, rows.size(), 0, 0);
  out.SetChildCardinality(rows.size());
}

struct PhaseTimer
{
  std::atomic<uint64_t> &total;
  std::chrono::steady_clock::time_point start= std::chrono::steady_clock::now();
  bool stopped= false;
  explicit PhaseTimer(std::atomic<uint64_t> &target) : total(target) {}
  ~PhaseTimer() { Stop(); }
  void Stop()
  {
    if (stopped) return;
    stopped= true;
    total.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - start).count()), std::memory_order_relaxed);
  }
};

static bool MaterializeRows(duckdb::Connection &connection, const std::string &schema, const std::string &table,
                            StageRows &rows, std::string &name, std::string &error)
{
  name= CdcStage::TableName(schema, table, rows.generation, rows.worker);
#ifdef DUCKDB_CDC_TEST_HOOKS
  if (std::getenv("DUCKDB_CDC_TEST_MATERIALIZE_LOG"))
    sql_print_information("DuckDB CDC test: in-memory rows of %s.%s materialised", schema.c_str(), table.c_str());
#endif
  auto created= myduck::duckdb_query(
      connection, "CREATE TABLE IF NOT EXISTS cdc_stage.main." + quote_duckdb_identifier(name) +
                      " AS SELECT *, FALSE AS \"#mdb_delete_flag\", CAST(0 AS BIGINT) AS \"#mdb_row_no\", "
                      "CAST(0 AS BIGINT) AS \"#mdb_trx_no\" FROM " + quote_duckdb_identifier(schema) + "." +
                      quote_duckdb_identifier(table) + " LIMIT 0");
  if (created->HasError())
  {
    error= created->GetError();
    return true;
  }
  try
  {
    duckdb::Appender appender(connection, duckdb::Identifier("cdc_stage"), duckdb::Identifier("main"),
                              duckdb::Identifier(name));
    for (auto &chunk : rows.chunks)
      appender.AppendDataChunk(*chunk);
    appender.Close();
  }
  catch (const std::exception &e)
  {
    error= e.what();
    return true;
  }
  return false;
}

using RowGroup= std::pair<const StageRows *, uint32_t>;

struct RowsPlan
{
  std::string schema, table, pk_list, target, keys_name, keys_table, match;
  std::string keys_key;
  std::vector<std::shared_ptr<StageRows>> rows;
  std::map<RowGroup, std::vector<duckdb::sel_t>> inserts;
  // Distinct keys the winner selection kept, filled by PrepareRows: the batch collapse factor of
  // this table, which no other figure of the merge carries.
  uint64_t keys= 0;
  bool keys_reused= false;
};

static std::string KeysCacheKey(const std::string &schema, const std::string &table,
                                const std::string &pk_list)
{
  return schema + '\x1f' + table + '\x1f' + pk_list;
}

static std::string KeysTableName(const std::string &schema, const std::string &table)
{
  uint64_t hash= 1469598103934665603ULL;
  for (const char c : schema + '\x1f' + table)
  {
    hash^= static_cast<unsigned char>(c);
    hash*= 1099511628211ULL;
  }
  return "cdc_keys_" + std::to_string(hash);
}

static bool SortableCell(const duckdb::LogicalType &type)
{
  switch (type.id())
  {
  case duckdb::LogicalTypeId::TINYINT:
  case duckdb::LogicalTypeId::SMALLINT:
  case duckdb::LogicalTypeId::INTEGER:
  case duckdb::LogicalTypeId::BIGINT:
  case duckdb::LogicalTypeId::UTINYINT:
  case duckdb::LogicalTypeId::USMALLINT:
  case duckdb::LogicalTypeId::UINTEGER:
  case duckdb::LogicalTypeId::UBIGINT:
  case duckdb::LogicalTypeId::FLOAT:
  case duckdb::LogicalTypeId::DOUBLE:
  case duckdb::LogicalTypeId::VARCHAR:
  case duckdb::LogicalTypeId::BLOB:
    return true;
  default:
    return false;
  }
}

// The staging key is a marker, a length and the little-endian bytes of each key column, so the byte
// order of the encoded keys is not the order of the columns. A sort of the delete side has to use
// the values themselves, and only these column types can be read without a conversion.
static bool SortableCells(const StageRows &stage)
{
  if (stage.pk_columns.empty())
    return false;
  for (auto column : stage.pk_columns)
    if (!SortableCell(stage.types[column]))
      return false;
  return true;
}

template <typename T>
static int CompareNumbers(const duckdb::Vector &left, duckdb::idx_t l, const duckdb::Vector &right,
                          duckdb::idx_t r)
{
  const T a= duckdb::FlatVector::GetData<T>(left)[l];
  const T b= duckdb::FlatVector::GetData<T>(right)[r];
  return a < b ? -1 : (b < a ? 1 : 0);
}

static int CompareCells(const duckdb::Vector &left, duckdb::idx_t l, const duckdb::Vector &right,
                        duckdb::idx_t r)
{
  const duckdb::string_t a= duckdb::FlatVector::GetData<duckdb::string_t>(left)[l];
  const duckdb::string_t b= duckdb::FlatVector::GetData<duckdb::string_t>(right)[r];
  const std::string_view sa(a.GetData(), a.GetSize()), sb(b.GetData(), b.GetSize());
  return sa < sb ? -1 : (sb < sa ? 1 : 0);
}

static int CompareCell(const StageRows &left, duckdb::idx_t column, uint32_t chunk, duckdb::idx_t row,
                       const StageRows &right, uint32_t right_chunk, duckdb::idx_t right_row)
{
  auto &lv= left.chunks[chunk]->data[column];
  auto &rv= right.chunks[right_chunk]->data[column];
  const bool null_left= duckdb::FlatVector::IsNull(lv, row);
  const bool null_right= duckdb::FlatVector::IsNull(rv, right_row);
  if (null_left || null_right)
    return null_left == null_right ? 0 : (null_left ? -1 : 1);
  switch (left.types[column].id())
  {
  case duckdb::LogicalTypeId::TINYINT: return CompareNumbers<int8_t>(lv, row, rv, right_row);
  case duckdb::LogicalTypeId::SMALLINT: return CompareNumbers<int16_t>(lv, row, rv, right_row);
  case duckdb::LogicalTypeId::INTEGER: return CompareNumbers<int32_t>(lv, row, rv, right_row);
  case duckdb::LogicalTypeId::BIGINT: return CompareNumbers<int64_t>(lv, row, rv, right_row);
  case duckdb::LogicalTypeId::UTINYINT: return CompareNumbers<uint8_t>(lv, row, rv, right_row);
  case duckdb::LogicalTypeId::USMALLINT: return CompareNumbers<uint16_t>(lv, row, rv, right_row);
  case duckdb::LogicalTypeId::UINTEGER: return CompareNumbers<uint32_t>(lv, row, rv, right_row);
  case duckdb::LogicalTypeId::UBIGINT: return CompareNumbers<uint64_t>(lv, row, rv, right_row);
  case duckdb::LogicalTypeId::FLOAT: return CompareNumbers<float>(lv, row, rv, right_row);
  case duckdb::LogicalTypeId::DOUBLE: return CompareNumbers<double>(lv, row, rv, right_row);
  case duckdb::LogicalTypeId::VARCHAR:
  case duckdb::LogicalTypeId::BLOB: return CompareCells(lv, row, rv, right_row);
  default: return 0;
  }
}

template <typename T>
static void CopyNumber(duckdb::Vector &target, duckdb::idx_t to, const duckdb::Vector &source,
                       duckdb::idx_t from)
{
  duckdb::FlatVector::GetDataMutable<T>(target)[to]= duckdb::FlatVector::GetData<T>(source)[from];
}

static void CopyCell(duckdb::Vector &target, duckdb::idx_t to, const StageRows &stage,
                     duckdb::idx_t column, uint32_t chunk, duckdb::idx_t row)
{
  auto &source= stage.chunks[chunk]->data[column];
  if (duckdb::FlatVector::IsNull(source, row))
  {
    duckdb::FlatVector::SetNull(target, to, true);
    return;
  }
  duckdb::FlatVector::SetNull(target, to, false);
  switch (stage.types[column].id())
  {
  case duckdb::LogicalTypeId::TINYINT: CopyNumber<int8_t>(target, to, source, row); break;
  case duckdb::LogicalTypeId::SMALLINT: CopyNumber<int16_t>(target, to, source, row); break;
  case duckdb::LogicalTypeId::INTEGER: CopyNumber<int32_t>(target, to, source, row); break;
  case duckdb::LogicalTypeId::BIGINT: CopyNumber<int64_t>(target, to, source, row); break;
  case duckdb::LogicalTypeId::UTINYINT: CopyNumber<uint8_t>(target, to, source, row); break;
  case duckdb::LogicalTypeId::USMALLINT: CopyNumber<uint16_t>(target, to, source, row); break;
  case duckdb::LogicalTypeId::UINTEGER: CopyNumber<uint32_t>(target, to, source, row); break;
  case duckdb::LogicalTypeId::UBIGINT: CopyNumber<uint64_t>(target, to, source, row); break;
  case duckdb::LogicalTypeId::FLOAT: CopyNumber<float>(target, to, source, row); break;
  case duckdb::LogicalTypeId::DOUBLE: CopyNumber<double>(target, to, source, row); break;
  case duckdb::LogicalTypeId::VARCHAR:
  case duckdb::LogicalTypeId::BLOB:
  {
    const duckdb::string_t value= duckdb::FlatVector::GetData<duckdb::string_t>(source)[row];
    duckdb::FlatVector::GetDataMutable<duckdb::string_t>(target)[to]=
        duckdb::StringVector::AddString(target, value.GetData(), value.GetSize());
    break;
  }
  default: break;
  }
}

static bool AcquireKeysTable(duckdb::Connection &side, const std::string &schema,
                             const std::string &table, const std::string &pk_list,
                             const std::string &target, std::string &name, bool &created,
                             std::string &error, std::string &cache_key)
{
  PhaseTimer shape_timer(cdc_stage_counters.keys_shape_us);
  std::string shape;
  auto described= myduck::duckdb_query(side, "DESCRIBE SELECT " + pk_list + " FROM " + target);
  if (described->HasError())
  {
    error= "keys shape: " + described->GetError();
    return true;
  }
  for (;;)
  {
    auto chunk= described->Fetch();
    if (!chunk)
      break;
    for (duckdb::idx_t r= 0; r < chunk->size(); ++r)
      shape+= chunk->GetValue(0, r).ToString() + ':' + chunk->GetValue(1, r).ToString() + ';';
  }
  shape_timer.Stop();
  cache_key= KeysCacheKey(schema, table, pk_list) + '' + shape;
  {
    std::lock_guard<std::mutex> guard(keys_table_mutex);
    auto found= keys_table_cache.find(cache_key);
    if (found != keys_table_cache.end())
    {
      const uint64_t limit= myduck::CdcExpKeyTableReuseLimit();
      if (limit == 0 || found->second.uses < limit)
      {
        name= found->second.name;
        created= false;
        return false;
      }
    }
  }
  name= KeysTableName(schema, table);
  const std::string qualified= "cdc_stage.main." + quote_duckdb_identifier(name);
  {
    std::lock_guard<std::mutex> guard(keys_table_mutex);
    for (auto entry= keys_table_cache.begin(); entry != keys_table_cache.end();)
      entry= entry->second.name == name ? keys_table_cache.erase(entry) : std::next(entry);
  }
  auto dropped= myduck::duckdb_query(side, "DROP TABLE IF EXISTS " + qualified);
  if (dropped->HasError())
  {
    error= "drop keys: " + dropped->GetError();
    return true;
  }
  // The DESCRIBE is not part of the create: it is published as keys_shape_us, and folding it into
  // keys_create_us would compare a shape read on one side with a create on the other.
  PhaseTimer created_timer(cdc_stage_counters.keys_create_us);
  auto statement= myduck::duckdb_query(side, "CREATE TABLE " + qualified + " AS SELECT " +
                                              pk_list + " FROM " + target + " LIMIT 0");
  if (statement->HasError())
  {
    error= "create keys: " + statement->GetError();
    return true;
  }
  created_timer.Stop();
  {
    std::lock_guard<std::mutex> guard(keys_table_mutex);
    keys_table_cache[cache_key]= {name, 0};
  }
  created= true;
  return false;
}

static bool PrepareRows(duckdb::Connection &side, const std::string &schema, const std::string &table,
                        const std::string &pk_list, std::vector<std::shared_ptr<StageRows>> rows,
                        RowsPlan &plan, std::string &error)
{
  std::sort(rows.begin(), rows.end(), [](const std::shared_ptr<StageRows> &a, const std::shared_ptr<StageRows> &b) {
    return a->generation != b->generation ? a->generation < b->generation : a->worker < b->worker;
  });
  struct Winner
  {
    const StageRows *rows;
    uint32_t chunk;
    uint32_t row;
    bool erase;
  };
  struct KeyHash
  {
    bool fnv= false;
    size_t operator()(std::string_view value) const
    {
      if (!fnv)
        return std::hash<std::string_view>()(value);
      uint64_t hash= 1469598103934665603ULL;
      for (const unsigned char c : value)
      {
        hash^= c;
        hash*= 1099511628211ULL;
      }
      return static_cast<size_t>(hash);
    }
  };
  using WinnerMap= std::unordered_map<std::string_view, Winner, KeyHash>;
  static thread_local WinnerMap reused_winners(0, KeyHash{true});
  const bool dedup_tuned= myduck::CdcExpDedupMap();
  size_t planned= 0;
  WinnerMap plain_winners(0, KeyHash{false});
  WinnerMap &winners= dedup_tuned ? reused_winners : plain_winners;
  winners.clear();
  if (dedup_tuned)
  {
    for (const auto &stage : rows)
      for (const auto &chunk : stage->chunks)
        planned+= chunk->size();
    winners.reserve(planned);
    cdc_stage_counters.dedup_map_runs.fetch_add(1, std::memory_order_relaxed);
  }
  PhaseTimer selection(cdc_stage_counters.selection_us);
  uint64_t input_rows= 0;
  uint64_t cross_hits= 0;
  for (const auto &stage : rows)
  {
    const size_t flag_column= stage->types.size() - 3;
    size_t cursor= 0;
    for (size_t c= 0; c < stage->chunks.size(); ++c)
    {
      auto &chunk= *stage->chunks[c];
      const auto *erased= duckdb::FlatVector::GetData<bool>(chunk.data[flag_column]);
      for (duckdb::idx_t i= 0; i < chunk.size(); ++i)
      {
        ++input_rows;
        auto placed= winners.try_emplace(stage->Key(cursor++));
        if (!placed.second)
          ++cross_hits;
        auto &winner= placed.first->second;
        winner.rows= stage.get();
        winner.chunk= static_cast<uint32_t>(c);
        winner.row= static_cast<uint32_t>(i);
        winner.erase= erased[i];
      }
    }
  }
  selection.Stop();
  cdc_stage_counters.stage_rows_in.fetch_add(input_rows, std::memory_order_relaxed);
  if (cross_hits)
    cdc_stage_counters.dedup_cross_hits.fetch_add(cross_hits, std::memory_order_relaxed);
  std::map<RowGroup, std::vector<duckdb::sel_t>> deletes;
  std::vector<std::pair<std::string_view, const Winner *>> ordered;
  const bool sorted= myduck::CdcExpSortKeys();
  if (sorted)
  {
    PhaseTimer sorted_keys(cdc_stage_counters.sort_keys_us);
    ordered.reserve(winners.size());
    for (const auto &entry : winners)
      ordered.emplace_back(entry.first, &entry.second);
    // The key table has to receive the keys in the order of the key columns; a sort of the encoded
    // keys is not that order, and rows grouped by stage chunk would turn the table into a
    // concatenation of sorted runs. The appended chunk keeps the order of this vector.
    const bool typed= !rows.empty() && SortableCells(*rows.front());
    if (typed)
      std::sort(ordered.begin(), ordered.end(), [](const auto &left, const auto &right) {
        const auto &a= *left.second, &b= *right.second;
        for (auto column : a.rows->pk_columns)
        {
          const int order= CompareCell(*a.rows, column, a.chunk, a.row, *b.rows, b.chunk, b.row);
          if (order)
            return order < 0;
        }
        return false;
      });
    else
      std::sort(ordered.begin(), ordered.end(),
                [](const auto &left, const auto &right) { return left.first < right.first; });
    cdc_stage_counters.sort_keys_runs.fetch_add(1, std::memory_order_relaxed);
  }
  else
  {
    for (const auto &entry : winners)
      deletes[{entry.second.rows, entry.second.chunk}].push_back(
          static_cast<duckdb::sel_t>(entry.second.row));
  }
  for (const auto &entry : winners)
  {
    const auto &winner= entry.second;
    if (!winner.erase)
      plan.inserts[{winner.rows, winner.chunk}].push_back(static_cast<duckdb::sel_t>(winner.row));
  }
  plan.keys= winners.size();
  plan.schema= schema;
  plan.table= table;
  plan.pk_list= pk_list;
  plan.target= quote_duckdb_identifier(schema) + "." + quote_duckdb_identifier(table);
  plan.rows= std::move(rows);
  const auto &names = plan.rows.front()->pk_names;
  const auto &text = plan.rows.front()->pk_text;
  for (size_t j= 0; j < names.size(); ++j)
  {
    if (j) plan.match+= " AND ";
    if (text[j])
      plan.match+= "encode(t." + names[j] + ") = encode(k." + names[j] + ")";
    else
      plan.match+= "t." + names[j] + " = k." + names[j];
  }
  if (winners.empty())
    return false;
  int encoding= -1;
  for (const auto &stage : plan.rows)
  {
    const int current= stage->int_encoded ? 1 : 0;
    if (encoding < 0)
      encoding= current;
    else if (encoding != current)
    {
      error= "key encoding changed inside a batch";
      return true;
    }
  }
  if (myduck::CdcExpKeyTableReuse())
  {
    bool created= false;
    std::string reuse_error;
    const bool failed= AcquireKeysTable(side, schema, table, pk_list, plan.target,
                                        plan.keys_name, created, reuse_error, plan.keys_key);
    if (failed)
    {
      error= reuse_error;
      return true;
    }
    plan.keys_table= "cdc_stage.main." + quote_duckdb_identifier(plan.keys_name);
    plan.keys_reused= true;
    if (created)
      cdc_stage_counters.key_table_reuse_creates.fetch_add(1, std::memory_order_relaxed);
    else
    {
      cdc_stage_counters.key_table_reuse_runs.fetch_add(1, std::memory_order_relaxed);
      PhaseTimer cleared(cdc_stage_counters.keys_clear_us);
      auto statement= myduck::duckdb_query(side, "DELETE FROM " + plan.keys_table);
      cleared.Stop();
      if (statement->HasError())
      {
        error= "clear keys: " + statement->GetError();
        return true;
      }
    }
  }
  else
  {
    plan.keys_name= "k_" + std::to_string(++stage_keys_counter);
    plan.keys_table= "cdc_stage.main." + quote_duckdb_identifier(plan.keys_name);
    PhaseTimer keys_create(cdc_stage_counters.keys_create_us);
    auto created= myduck::duckdb_query(side, "CREATE TABLE " + plan.keys_table + " AS SELECT " + pk_list +
                                                 " FROM " + plan.target + " LIMIT 0");
    keys_create.Stop();
    if (created->HasError())
    {
      error= "create keys: " + created->GetError();
      return true;
    }
  }
  PhaseTimer keys_fill(cdc_stage_counters.keys_fill_us);
  try
  {
    duckdb::Appender appender(side, duckdb::Identifier("cdc_stage"), duckdb::Identifier("main"),
                              duckdb::Identifier(plan.keys_name));
    if (sorted)
    {
      // One append per vector, from the ordered winners: the key table receives the keys of the
      // whole flush in the order of the key columns instead of one sorted run per stage chunk.
      const StageRows &first= *plan.rows.front();
      duckdb::vector<duckdb::LogicalType> key_types;
      for (auto column : first.pk_columns)
        key_types.push_back(first.types[column]);
      for (size_t start= 0; start < ordered.size(); start+= STANDARD_VECTOR_SIZE)
      {
        const size_t count= std::min<size_t>(STANDARD_VECTOR_SIZE, ordered.size() - start);
        duckdb::DataChunk keys;
        keys.Initialize(duckdb::Allocator::DefaultAllocator(), key_types, count);
        for (size_t c= 0; c < first.pk_columns.size(); ++c)
          for (size_t i= 0; i < count; ++i)
          {
            const auto &winner= *ordered[start + i].second;
            CopyCell(keys.data[c], i, *winner.rows, first.pk_columns[c], winner.chunk, winner.row);
          }
        keys.SetChildCardinality(count);
        appender.AppendDataChunk(keys);
      }
    }
    else
    {
      for (auto &group : deletes)
      {
        const StageRows &stage= *group.first.first;
        auto &chunk= *stage.chunks[group.first.second];
        duckdb::vector<duckdb::LogicalType> key_types;
        for (auto column : stage.pk_columns)
          key_types.push_back(stage.types[column]);
        duckdb::DataChunk keys;
        GatherRows(keys, chunk, stage.pk_columns, key_types, group.second);
        appender.AppendDataChunk(keys);
      }
    }
    appender.Close();
  }
  catch (const std::exception &e)
  {
    error= std::string("keys: ") + e.what();
    return true;
  }
  keys_fill.Stop();
  return false;
}

// Rows a DML statement reported. DuckDB answers a DELETE or an INSERT ... SELECT with one row of
// one column holding the number of rows it touched. A result without that row leaves the figure
// unknown rather than guessed from the number of keys, which is a different quantity.
static int64_t StatementRows(duckdb::QueryResult &result)
{
  if (result.HasError())
    return -1;
  auto chunk= result.Fetch();
  if (!chunk || chunk->size() == 0)
    return -1;
  return chunk->GetValue(0, 0).GetValue<int64_t>();
}

static void AccountStatementRows(duckdb::QueryResult &result, std::atomic<uint64_t> &rows,
                                 std::atomic<uint64_t> *unknown)
{
  const int64_t counted= StatementRows(result);
  if (counted >= 0)
    rows.fetch_add(uint64_t(counted), std::memory_order_relaxed);
  else if (unknown)
    unknown->fetch_add(1, std::memory_order_relaxed);
}

static bool ApplyRows(duckdb::Connection &connection, duckdb::Connection &side, RowsPlan &plan, std::string &error)
{
  if (!plan.keys_table.empty())
  {
    PhaseTimer deleted(cdc_stage_counters.delete_us);
    auto removed= myduck::duckdb_query(connection, "DELETE FROM " + plan.target + " AS t WHERE EXISTS (SELECT 1 FROM " +
                                                       plan.keys_table + " AS k WHERE " + plan.match + ")");
    deleted.Stop();
    AccountStatementRows(*removed, cdc_stage_counters.rows_deleted,
                         &cdc_stage_counters.rows_deleted_unknown);
    if (!plan.keys_reused)
    {
      PhaseTimer dropped_timer(cdc_stage_counters.keys_drop_us);
      auto dropped= myduck::duckdb_query(side, "DROP TABLE IF EXISTS " + plan.keys_table);
      dropped_timer.Stop();
      if (dropped->HasError())
      {
        if (removed->HasError())
        {
          error= "delete: " + removed->GetError();
          return true;
        }
        error= "drop keys: " + dropped->GetError();
        return true;
      }
    }
    if (removed->HasError())
    {
      error= "delete: " + removed->GetError();
      return true;
    }
    if (plan.keys_reused)
    {
      PhaseTimer released(cdc_stage_counters.keys_release_us);
      auto cleared= myduck::duckdb_query(side, "DELETE FROM " + plan.keys_table);
      released.Stop();
      if (cleared->HasError())
      {
        error= "release keys: " + cleared->GetError();
        return true;
      }
      cdc_stage_counters.key_table_releases.fetch_add(1, std::memory_order_relaxed);
      std::lock_guard<std::mutex> guard(keys_table_mutex);
      auto found= keys_table_cache.find(plan.keys_key);
      if (found != keys_table_cache.end())
        ++found->second.uses;
    }
    plan.keys_table.clear();
  }
  if (plan.inserts.empty())
    return false;
#ifdef DUCKDB_CDC_TEST_HOOKS
  sql_print_information("DuckDB CDC test: inserting winners of %s.%s", plan.schema.c_str(), plan.table.c_str());
#endif
  // The appender reports no row count, but the groups it is fed are the rows themselves.
  uint64_t inserted= 0;
  for (const auto &group : plan.inserts)
    inserted+= group.second.size();
  PhaseTimer inserted_timer(cdc_stage_counters.insert_us);
  try
  {
    duckdb::Appender appender(connection, duckdb::Identifier(plan.schema), duckdb::Identifier(plan.table));
    for (auto &group : plan.inserts)
    {
      const StageRows &stage= *group.first.first;
      auto &chunk= *stage.chunks[group.first.second];
      const size_t columns= stage.types.size() - 3;
      duckdb::vector<duckdb::LogicalType> types(stage.types.begin(), stage.types.begin() + columns);
      std::vector<duckdb::idx_t> all(columns);
      for (size_t j= 0; j < columns; ++j)
        all[j]= j;
      duckdb::DataChunk projected;
      GatherRows(projected, chunk, all, types, group.second);
      appender.AppendDataChunk(projected);
    }
    appender.Close();
  }
  catch (const std::exception &e)
  {
    error= std::string("inserts: ") + e.what();
    return true;
  }
  inserted_timer.Stop();
  cdc_stage_counters.rows_inserted.fetch_add(inserted, std::memory_order_relaxed);
  return false;
}

static void DropKeysTables(duckdb::Connection &side, const std::map<std::pair<std::string, std::string>, RowsPlan> &plans)
{
  for (const auto &plan : plans)
    if (!plan.second.keys_table.empty())
    {
      myduck::duckdb_query(side, "DROP TABLE IF EXISTS " + plan.second.keys_table);
      std::lock_guard<std::mutex> guard(keys_table_mutex);
      for (auto entry= keys_table_cache.begin(); entry != keys_table_cache.end();)
        entry= "cdc_stage.main." + quote_duckdb_identifier(entry->second.name) == plan.second.keys_table
                   ? keys_table_cache.erase(entry)
                   : std::next(entry);
    }
}

// How many connections the merge spreads its tables over. Set from the environment because the
// plugin cannot reach this module without an ABI change, and one is the behaviour the engine has
// always had.
static unsigned MergeWorkers()
{
#ifdef DUCKDB_CDC_TEST_HOOKS
  static const unsigned value= [] {
    const char *text= std::getenv("DUCKDB_CDC_MERGE_WORKERS");
    int n= text ? std::atoi(text) : 1;
    if (n < 1) n= 1;
    if (n > 8) n= 8;
    return static_cast<unsigned>(n);
  }();
  return value;
#else
  return 1;
#endif
}

static bool ApplyMaterialized(duckdb::Connection &connection, const std::string &schema,
                              const std::string &table, const MergeTarget &target, std::string &error)
{
  const std::string name= quote_duckdb_identifier(schema) + "." + quote_duckdb_identifier(table);
    std::string keys, rows;
    for (const auto &stage : target.tables)
    {
      const std::string source=
          "cdc_stage.main." + quote_duckdb_identifier(stage.second);
      if (!keys.empty())
      {
        keys+= " UNION ALL ";
        rows+= " UNION ALL ";
      }
      keys+= "SELECT " + target.pk_list + " FROM " + source;
      rows+= "SELECT *, CAST(" + std::to_string(stage.first) +
             " AS BIGINT) AS \"#mdb_batch_no\" FROM " + source;
    }
    PhaseTimer deleted(cdc_stage_counters.delete_us);
    auto removed= myduck::duckdb_query(
        connection, "DELETE FROM " + name + " WHERE (" + target.pk_list +
                        ") IN (SELECT " + target.pk_list + " FROM (" + keys +
                        ") GROUP BY " + target.pk_list + ")");
    deleted.Stop();
    if (removed->HasError())
    {
      error= removed->GetError();
      return true;
    }
    PhaseTimer inserted(cdc_stage_counters.insert_us);
    auto added= myduck::duckdb_query(
        connection,
        "INSERT INTO " + name + " SELECT " + target.col_list + " FROM (" +
            rows + ") QUALIFY ROW_NUMBER() OVER (PARTITION BY " +
            target.pk_list +
            " ORDER BY \"#mdb_batch_no\" DESC, \"#mdb_row_no\" DESC) = 1 AND NOT "
            "\"#mdb_delete_flag\"");
    inserted.Stop();
    if (added->HasError())
    {
      error= added->GetError();
      return true;
    }
    // Both statements report the rows they touched. The row count is not the key count: the
    // INSERT keeps the winners and the DELETE removes the target rows those keys name.
    AccountStatementRows(*removed, cdc_stage_counters.rows_deleted,
                         &cdc_stage_counters.rows_deleted_unknown);
    AccountStatementRows(*added, cdc_stage_counters.rows_inserted, nullptr);
  return false;
}

static bool MergeStage(duckdb::Connection &connection, uint64_t first, uint64_t last, std::string &error)
{
  std::map<std::pair<std::string, std::string>, MergeTarget> targets;
  {
    std::lock_guard<std::mutex> guard(stage_mutex);
    for (auto found= stage_targets.lower_bound(first);
         found != stage_targets.end() && found->first <= last; ++found)
      for (const auto &entry : found->second)
      {
        auto &target= targets[entry.first];
        target.pk_list= entry.second.pk_list;
        target.col_list= entry.second.col_list;
        for (const auto &name : entry.second.tables)
          target.tables.emplace_back(found->first, name);
        for (const auto &rows : entry.second.rows)
          target.rows.push_back(rows);
      }
  }
  // The stage rows this merge is about to consume, taken by generation so that rows staged for a
  // later batch cannot be counted into this flush.
  const uint64_t staged= cdc_stage_counters.TakeStageRows(first, last);
  std::shared_ptr<duckdb::Connection> side;
  std::map<std::pair<std::string, std::string>, RowsPlan> plans;
  const bool failed= [&] {
    for (auto &entry : targets)
    {
      auto &target= entry.second;
      if (target.rows.empty())
        continue;
      if (!side)
      {
        side= DuckdbManager::CreateConnection();
        if (!side)
        {
          error= "DuckDB connection unavailable";
          return true;
        }
      }
      if (target.tables.empty())
      {
        if (PrepareRows(*side, entry.first.first, entry.first.second, target.pk_list, target.rows,
                        plans[entry.first], error))
          return true;
        continue;
      }
      for (const auto &rows : target.rows)
      {
        std::string materialized;
        {
          PhaseTimer materialized_timer(cdc_stage_counters.materialize_us);
          if (MaterializeRows(*side, entry.first.first, entry.first.second, *rows, materialized, error))
            return true;
        }
        target.tables.emplace_back(rows->generation, materialized);
        {
          std::lock_guard<std::mutex> guard(stage_mutex);
          auto &registered= stage_targets[rows->generation][entry.first];
          if (std::find(registered.tables.begin(), registered.tables.end(), materialized) == registered.tables.end())
            registered.tables.push_back(materialized);
          registered.rows.erase(std::remove(registered.rows.begin(), registered.rows.end(), rows),
                                registered.rows.end());
        }
      }
    }
    // One work item per table, whichever way that table's rows arrived. The tables are
    // independent of each other, so their statements need not run in turn: on eight tables of
    // 200,000 rows the same deletes took 58.30 ms on one connection and 18.27 ms across four,
    // with the duckdb thread count pinned to one on every connection so that the number of
    // connections is the only difference.
    struct Item
    {
      RowsPlan *plan= nullptr;
      std::pair<std::string, std::string> key;
      MergeTarget *target= nullptr;
    };
    std::vector<Item> items;
    for (auto &entry : targets)
    {
      auto &target= entry.second;
      auto planned= plans.find(entry.first);
      Item item;
      item.key= entry.first;
      if (planned != plans.end())
      {
        cdc_stage_counters.merge_rows_targets.fetch_add(1, std::memory_order_relaxed);
        item.plan= &planned->second;
      }
      else
      {
        cdc_stage_counters.merge_table_targets.fetch_add(1, std::memory_order_relaxed);
        item.target= &target;
      }
      items.push_back(std::move(item));
    }
    // Serially, and measured to stay that way: spreading these over four connections with
    // DUCKDB_CDC_MERGE_WORKERS made the merge 3.6 times slower, 191.6 ms per flush against 53.1,
    // over three interleaved pairs. The microbenchmark that promised otherwise ran bare DELETEs
    // with one duckdb thread each; here every connection brings its own pool and the writes
    // contend. What the counters still say is worth keeping: which path a table takes.
    const unsigned workers= MergeWorkers();
    if (workers <= 1 || items.size() < 2)
    {
      for (auto &item : items)
      {
        if (item.plan)
        {
          if (ApplyRows(connection, *side, *item.plan, error))
            return true;
        }
        else if (ApplyMaterialized(connection, item.key.first, item.key.second, *item.target, error))
          return true;
      }
    }
#ifdef DUCKDB_CDC_TEST_HOOKS
    else
    {
      // The thread count is a database setting, not a connection one, so the stand pins it for the
      // whole run; what this spreads is the tables, one connection each.
      std::atomic<size_t> next(0);
      std::mutex first_mutex;
      std::string first_error;
      std::atomic<bool> bad(false);
      const unsigned count= std::min<unsigned>(workers, static_cast<unsigned>(items.size()));
      std::vector<std::thread> pool;
      pool.reserve(count);
      for (unsigned w= 0; w < count; ++w)
        pool.emplace_back([&] {
          auto worker= DuckdbManager::CreateConnection();
          auto own_side= DuckdbManager::CreateConnection();
          if (!worker || !own_side)
          {
            std::lock_guard<std::mutex> guard(first_mutex);
            if (!bad.exchange(true)) first_error= "DuckDB connection unavailable";
            return;
          }
          for (;;)
          {
            const size_t index= next.fetch_add(1);
            if (index >= items.size() || bad.load()) return;
            auto &item= items[index];
            std::string local_error;
            const bool failed= item.plan ? ApplyRows(*worker, *own_side, *item.plan, local_error)
                                         : ApplyMaterialized(*worker, item.key.first, item.key.second,
                                                             *item.target, local_error);
            if (failed)
            {
              std::lock_guard<std::mutex> guard(first_mutex);
              if (!bad.exchange(true)) first_error= local_error;
              return;
            }
          }
        });
      for (auto &worker : pool) worker.join();
      if (bad.load())
      {
        error= first_error;
        return true;
      }
      cdc_stage_counters.merge_parallel_runs.fetch_add(1, std::memory_order_relaxed);
      cdc_stage_counters.merge_parallel_tables.store(items.size(), std::memory_order_relaxed);
    }
#endif
    return false;
  }();
  if (failed && side)
    DropKeysTables(*side, plans);
  // The figures of this flush: the rows it consumed, the keys the in-memory selection kept and the
  // rows it touched. A merge of materialised stage tables selects its winners in SQL, so it has no
  // key count to report; the gauges keep the last figure a selection did produce.
  cdc_stage_counters.flush_stage_rows.store(staged, std::memory_order_relaxed);
  uint64_t keys= 0;
  for (const auto &plan : plans)
    keys+= plan.second.keys;
  if (!plans.empty())
  {
    cdc_stage_counters.flush_keys.store(keys, std::memory_order_relaxed);
    cdc_stage_counters.flush_keys_total.fetch_add(keys, std::memory_order_relaxed);
  }
  return failed;
}

bool CdcStage::Merge(duckdb::Connection &connection, uint64_t first,
                     uint64_t last, std::string &error)
{
  if (!MergeStage(connection, first, last, error))
    return false;
  sql_print_error("DuckDB CDC: merging staged rows failed: %s", error.c_str());
  return true;
}

static bool RetentionWants(const std::pair<std::string, std::string> &target)
{
  std::lock_guard<std::mutex> guard(retain_mutex);
  return retention.active && !retention.broken && SameName(target.first, retention.target.first) &&
         SameName(target.second, retention.target.second);
}

bool CdcStage::Clear(uint64_t first, uint64_t last, std::string &error)
{
  std::vector<std::string> names;
  std::map<std::pair<std::string, std::string>, StageTarget> cleared;
  {
    std::lock_guard<std::mutex> guard(stage_mutex);
    auto found= stage_targets.lower_bound(first);
    while (found != stage_targets.end() && found->first <= last)
    {
      for (const auto &entry : found->second)
      {
        auto &target= cleared[entry.first];
        target.pk_list= entry.second.pk_list;
        for (const auto &name : entry.second.tables)
        {
          names.push_back(name);
          target.tables.push_back(name);
        }
        for (const auto &rows : entry.second.rows)
          target.rows.push_back(rows);
      }
      found= stage_targets.erase(found);
    }
  }
  bool retain= true;
  for (auto &entry : cleared)
  {
    if (entry.second.rows.empty() || !RetentionWants(entry.first))
      continue;
    auto connection= DuckdbManager::CreateConnection();
    std::string materialize_error;
    bool failed= !connection;
    if (failed)
      materialize_error= "DuckDB connection unavailable";
    for (const auto &rows : entry.second.rows)
    {
      if (failed)
        break;
      std::string materialized;
      {
        PhaseTimer retained(cdc_stage_counters.retention_materialize_us);
        failed= MaterializeRows(*connection, entry.first.first, entry.first.second, *rows, materialized,
                                materialize_error);
      }
      if (failed)
        break;
      names.push_back(materialized);
      entry.second.tables.push_back(materialized);
    }
    if (failed)
    {
      std::lock_guard<std::mutex> guard(retain_mutex);
      retention.broken= true;
      retain= false;
      sql_print_warning("DuckDB CDC: online compaction of %s.%s is abandoned, its changed keys could not be kept: %s",
                        entry.first.first.c_str(), entry.first.second.c_str(), materialize_error.c_str());
    }
  }
  if (names.empty())
    return false;
  if (retain)
    for (const auto &entry : cleared)
      RetainStageKeys(entry.first, entry.second.tables, entry.second.pk_list);
  auto connection= DuckdbManager::CreateConnection();
  if (!connection)
  {
    error= "DuckDB connection unavailable";
    return true;
  }
  return DropStageTables(*connection, names, error);
}

bool CdcStage::ClearAll(std::string &error)
{
  {
    std::lock_guard<std::mutex> guard(stage_mutex);
    stage_targets.clear();
  }
  {
    std::lock_guard<std::mutex> guard(keys_table_mutex);
    keys_table_cache.clear();
  }
  {
    std::lock_guard<std::mutex> guard(retain_mutex);
    if (retention.active)
      retention.broken= true;
  }
  auto connection= DuckdbManager::CreateConnection();
  if (!connection)
  {
    error= "DuckDB connection unavailable";
    return true;
  }
  auto attached= myduck::duckdb_query(
      *connection, "ATTACH IF NOT EXISTS ':memory:' AS cdc_stage");
  if (attached->HasError())
  {
    error= attached->GetError();
    return true;
  }
  auto listed= myduck::duckdb_query(
      *connection, "SELECT table_name FROM duckdb_tables() WHERE "
                   "database_name='cdc_stage'");
  if (listed->HasError())
  {
    error= listed->GetError();
    return true;
  }
  std::vector<std::string> names;
  while (auto chunk= listed->Fetch())
    for (size_t row= 0; row < chunk->size(); ++row)
      names.push_back(chunk->GetValue(0, row).ToString());
  return DropStageTables(*connection, names, error);
}

void CdcStage::RetainBegin(const std::string &schema, const std::string &table,
                           const std::string &keys_table)
{
  RetainEnd();
  std::lock_guard<std::mutex> guard(retain_mutex);
  retention.active= true;
  retention.target= {schema, table};
  retention.keys_table= keys_table;
}

bool CdcStage::RetainRotate(const std::string &keys_table, std::string &previous,
                            bool &filled, std::string &pk_list, uint64_t &rows)
{
  std::lock_guard<std::mutex> guard(retain_mutex);
  previous= retention.keys_table;
  filled= retention.filled;
  pk_list= retention.pk_list;
  rows= retention.rows;
  retention.keys_table= keys_table;
  retention.filled= false;
  retention.rows= 0;
  return retention.active && !retention.broken;
}

void CdcStage::RetainBreak(const std::string &schema, const std::string &table)
{
#ifdef DUCKDB_CDC_TEST_HOOKS
  sql_print_information("DuckDB CDC test: DDL hook for %s.%s", schema.c_str(), table.c_str());
#endif
  std::lock_guard<std::mutex> guard(retain_mutex);
  if (!retention.active || retention.broken || !SameName(schema, retention.target.first) ||
      !SameName(table, retention.target.second))
    return;
  retention.broken= true;
  sql_print_information("DuckDB CDC: online compaction of %s.%s is abandoned, the table was changed by DDL",
                        retention.target.first.c_str(), retention.target.second.c_str());
}

void CdcStage::RetainRelease(const std::string &keys_table, uint64_t rows)
{
  {
    std::lock_guard<std::mutex> guard(retain_mutex);
    auto found= std::find(retention.created.begin(), retention.created.end(), keys_table);
    if (found == retention.created.end())
      return;
    retention.created.erase(found);
    retention.held-= std::min(retention.held, rows);
    auto sized= retention.table_bytes.find(keys_table);
    if (sized != retention.table_bytes.end())
    {
      retention.held_bytes-= std::min(retention.held_bytes, sized->second);
      retention.table_bytes.erase(sized);
    }
  }
  auto connection= DuckdbManager::CreateConnection();
  if (!connection)
    return;
  std::string ignored;
  DropStageTables(*connection, {keys_table}, ignored);
}

bool CdcStage::RetainPeek(std::string &keys_table, bool &filled, std::string &pk_list,
                          uint64_t &rows)
{
  std::lock_guard<std::mutex> guard(retain_mutex);
  keys_table= retention.keys_table;
  filled= retention.filled;
  pk_list= retention.pk_list;
  rows= retention.rows;
  return retention.active && !retention.broken;
}

void CdcStage::RetainEnd()
{
  std::vector<std::string> names;
  {
    std::lock_guard<std::mutex> guard(retain_mutex);
    names.swap(retention.created);
    retention= Retention();
  }
  if (names.empty())
    return;
  auto connection= DuckdbManager::CreateConnection();
  if (!connection)
    return;
  std::string ignored;
  DropStageTables(*connection, names, ignored);
}

}
