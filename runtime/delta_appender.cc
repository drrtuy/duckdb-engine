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
#include "duckdb_context.h"
#include "dt_stage.h"
#include "dt_stage_rows.h"
#include "dt_stage_catalog.h"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <atomic>
#include <map>
#include <mutex>
#include <set>
#include <unordered_map>
#include <string_view>
#include <vector>
#include "duckdb_query.h"
#include "duckdb_config.h"
#include "ddl_convertor.h"
#include "dml_convertor.h"
#include "duckdb_timezone.h"
#include "duckdb_handler_errors.h"
#include "my_decimal.h"
#include "mariadb_compat.h"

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

/*
  A constraint violation, such as a FOREIGN KEY violation, is the user's error
  and is reported to the client only. The Appender rethrows DuckDB errors as
  the base duckdb::Exception, so the class cannot be matched in a catch; the
  type is read from the error data. Returns the message to report.
*/
static std::string appender_error_message(const std::exception &ex,
                                          const char *what_failed)
{
  /* Reporting must not replace the original error with another one. */
  try
  {
    duckdb::ErrorData err(ex);
    if (err.Type() != duckdb::ExceptionType::CONSTRAINT)
      sql_print_error("DuckDB: %s: %s", what_failed, err.Message().c_str());
    return err.Message();
  }
  catch (...)
  {
    sql_print_error("DuckDB: %s: %s", what_failed, ex.what());
    return ex.what();
  }
}

void UndoableAppender::keep_first(duckdb::idx_t rows)
{
  column= 0;
  const duckdb::idx_t collected= collection->Count();
  if (rows >= collected)
  {
    for (auto &vector : chunk.data)
      for (duckdb::idx_t i= rows - collected; i < STANDARD_VECTOR_SIZE; i++)
        duckdb::FlatVector::SetNull(vector, i, false);
    chunk.SetCardinalityUnsafe(rows - collected);
    return;
  }
  auto kept= duckdb::make_uniq<duckdb::ColumnDataCollection>(allocator,
                                                             GetActiveTypes());
  duckdb::DataChunk part;
  duckdb::ColumnDataScanState scan;
  collection->InitializeScanChunk(part);
  collection->InitializeScan(scan);
  while (kept->Count() < rows && collection->Scan(scan, part))
  {
    if (kept->Count() + part.size() > rows)
      part.SetCardinality(rows - kept->Count());
    kept->Append(part);
  }
  collection= std::move(kept);
  chunk.Reset();
}

bool DeltaAppender::undo_statement()
{
  if (m_appender->flushes() == m_earlier_flushes)
  {
    m_appender->keep_first(m_earlier_rows);
    return false;
  }
  if (!m_use_tmp_table)
    return true;
  m_appender->Clear();
  auto ret= myduck::duckdb_query(
      *m_con, "DELETE FROM main." + quote_duckdb_identifier(m_tmp_table_name) +
                  " WHERE \"#mdb_row_no\" > " +
                  std::to_string(m_earlier_row_no));
  return ret->HasError();
}

bool DeltaAppenders::undo_statement()
{
  for (auto it= m_append_infos.begin(); it != m_append_infos.end();)
  {
    if (it->second->undo_statement())
      return true;
    if (it->second->has_earlier_rows())
      ++it;
    else
    {
      it->second->discard();
      it= m_append_infos.erase(it);
    }
  }
  return false;
}

int DeltaAppender::append_row_insert(TABLE *table, longlong row_id,
                                     const MY_BITMAP *blob_type_map,
                                     bool replaces_old)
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
      if (replaces_old && !m_in_order)
        m_appender->Append(nullptr);
      else
        m_appender->Append<int64_t>(0);
      m_appender->Append<int64_t>(m_stage ? myduck::CdcStage::NextRow() : m_row_count);
      m_appender->Append<int64_t>(row_id);
    }

    m_appender->EndRow();
  }
  catch (std::exception &ex)
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_APPEND_ERROR,
             appender_error_message(ex, "Appender error").c_str(),
             "DuckDB Appender");
    return HA_DUCKDB_APPEND_ERROR;
  }

  return 0;
}

/** A batch finds old rows by row id or by primary key only */
static bool can_find_row(const TABLE *table, longlong row_id)
{
  return row_id >= 0 ||
         (row_id == -1 && table->s->primary_key != MAX_KEY);
}

int DeltaAppender::append_row_update(TABLE *table, longlong row_id,
                                     const uchar *old_row)
{
  if (!can_find_row(table, row_id))
    return HA_DUCKDB_APPEND_ERROR;
  m_has_update= true;
  m_by_row_id|= row_id >= 0;
  bool key_changed= !old_row || !m_use_tmp_table;
  for (uint i= 0; !key_changed && i < table->s->fields; i++)
  {
    Field *field= table->field[i];
    if (bitmap_is_set(&m_pk_bitmap, field->field_index) &&
        (field->is_null_in_record(old_row) != field->is_null() ||
         field->cmp_binary(field->ptr, old_row + field->offset(table->record[0]))))
      key_changed= true;
  }
  if (key_changed && append_row_delete(table, row_id, old_row))
    return HA_DUCKDB_APPEND_ERROR;
  m_changes_keys|= key_changed;
  if (key_changed)
    m_has_order|= current_thd->lex->first_select_lex()->order_list.elements;
  return append_row_insert(table, row_id, nullptr, !key_changed)
             ? HA_DUCKDB_APPEND_ERROR
             : 0;
}

int DeltaAppender::append_row_delete(TABLE *table, longlong row_id,
                                     const uchar *old_row)
{
  if (!m_use_tmp_table)
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_APPEND_ERROR,
             "Delete requires a mixed batch", "DuckDB Appender");
    return HA_DUCKDB_APPEND_ERROR;
  }
  if (!can_find_row(table, row_id))
    return HA_DUCKDB_APPEND_ERROR;

  ++m_row_count;
  m_has_delete= true;
  m_by_row_id|= row_id >= 0;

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
      m_appender->Append<int64_t>(row_id);
    }

    m_appender->EndRow();
  }
  catch (std::exception &ex)
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_DUCKDB_APPEND_ERROR,
             appender_error_message(ex, "Appender error").c_str(),
             "DuckDB Appender");
    return HA_DUCKDB_APPEND_ERROR;
  }

  return 0;
}

/* An ENUM or SET sorts by its number, and DuckDB has the text */
static std::string number_of_enum(const Field *field, const std::string &name)
{
  const TYPELIB *labels= myduck::labels_of(static_cast<const Field_enum *>(field));
  std::string list, bits;
  for (uint i= 0; i < labels->count; i++)
  {
    String label;
    uint errors;
    label.copy(labels->type_names[i], labels->type_lengths[i], field->charset(),
               &my_charset_utf8mb4_bin, &errors);
    const std::string literal=
        duckdb::SQLString::ToString(std::string(label.ptr(), label.length()));
    list+= (i ? ", " : "") + literal;
    bits+= (i ? " + " : "") + ("if(list_contains(string_split(" + name) +
           "::VARCHAR, ','), " + literal + "), " +
           std::to_string(1ULL << i) + "::UBIGINT, 0::UBIGINT)";
  }
  if (field->real_type() == MYSQL_TYPE_SET)
    return "(" + bits + ")";
  return "list_position([" + list + "], " + name + "::VARCHAR)";
}

std::string key_order(const Field *field)
{
  const std::string name= quote_duckdb_identifier(field->field_name.str,
                                                  field->field_name.length);
  if (has_weights_as_key(field))
    return "mariadb_weights(" + name + ", " +
           std::to_string(field->charset()->number) + ")";
  if (has_padded_key(field))
    return "rtrim(" + name + ", ' ')";
  return field->real_type() == MYSQL_TYPE_ENUM ||
                 field->real_type() == MYSQL_TYPE_SET
             ? number_of_enum(field, name)
             : name;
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
        m_appender= std::make_unique<UndoableAppender>(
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
          " NULL::BIGINT AS \"#mdb_row_no\","
          " NULL::BIGINT AS \"#mdb_row_id\" FROM "
       << quote_duckdb_identifier(m_schema_name) << "."
       << quote_duckdb_identifier(m_table_name) << " LIMIT 0;";

    auto ret= myduck::duckdb_query(*m_con, ss.str());
    if (ret->HasError())
      return true;

    std::string schema_name("main");
    try
    {
      m_appender= std::make_unique<UndoableAppender>(
          *m_con, duckdb::Identifier(schema_name),
          duckdb::Identifier(m_tmp_table_name));
    }
    catch (std::exception &ex)
    {
      sql_print_error("DuckDB: Appender init error (tmp): %s", ex.what());
      return true;
    }
    }

    const bool has_key= table->s->primary_key != MAX_KEY;
    m_pk_columns= myduck::key_columns(table);
    if (!has_key && m_in_order)
      return true;
    if (my_bitmap_init(&m_pk_bitmap, nullptr, table->s->fields))
      return true;
    const KEY *key_info=
        has_key ? table->key_info + table->s->primary_key : nullptr;
    const KEY_PART_INFO *key_part= has_key ? key_info->key_part : nullptr;
    for (uint i= 0; has_key && i < key_info->user_defined_key_parts;
         i++, key_part++)
    {
      if (i)
      {
        m_pk_list+= ", ";
        m_pk_values+= ", ";
      }
      const Field *field= key_part->field;
      const auto name= quote_duckdb_identifier(field->field_name.str,
                                               field->field_name.length);
      const bool text= !m_stage && m_appender->GetActiveTypes().at(field->field_index).id() ==
                                      duckdb::LogicalTypeId::VARCHAR;
      m_pk_list+= text ? "encode(" + name + ")" : name;
      m_pk_values+= key_order(field);
      m_pk_names.emplace_back(field->field_name.str, field->field_name.length);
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
      m_appender= std::make_unique<UndoableAppender>(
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
    else
    {
      /* An older column is a DOUBLE or a DECIMAL(38, dec) */
      appender->Append(
          duckdb::Value(long_decimal_text(field))
              .DefaultCastAs(appender->GetActiveTypes().at(
                  field->field_index)));
    }
    break;
  }
  case MYSQL_TYPE_DATE:
  case MYSQL_TYPE_NEWDATE: {
    appender->Append<duckdb::date_t>(
        static_cast<duckdb::date_t>(myduck::get_date_days(field)));
    break;
  }
  case MYSQL_TYPE_DATETIME:
  case MYSQL_TYPE_DATETIME2: {
    /* Compute microseconds since Unix epoch directly, supporting
       dates before 1970 (which TIME_to_gmt_sec cannot handle). */
    appender->Append<duckdb::timestamp_t>(
        static_cast<duckdb::timestamp_t>(myduck::get_datetime_micros(field)));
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
    trim_char(field, tmp);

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
    {
      m_is_blob.resize(field->table->s->fields, -1);
      signed char &known= m_is_blob[field->field_index];
      if (known < 0)
        known= FieldConvertor::convert_type(field) == "BLOB";
      is_blob= known;
    }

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
  if (!delete_flag)
  {
    ss << "INSERT INTO " << quote_duckdb_identifier(m_schema_name) << "."
       << quote_duckdb_identifier(m_table_name) << " ";
    if (m_in_order)
      appendLatestRowsQuery(ss, m_col_list, m_pk_list, m_tmp_table_name);
    else
      ss << "SELECT " << m_col_list << " FROM main."
         << quote_duckdb_identifier(m_tmp_table_name)
         << " WHERE \"#mdb_delete_flag\" IS NOT TRUE";
    ss << ";";
  }
  else
  {
    const std::string table= quote_duckdb_identifier(m_schema_name) + "." +
                             quote_duckdb_identifier(m_table_name);
    if (m_by_row_id)
    {
      ss << "DELETE FROM " << table
         << " WHERE rowid IN (SELECT \"#mdb_row_id\" FROM main."
         << quote_duckdb_identifier(m_tmp_table_name)
         << " WHERE \"#mdb_delete_flag\" IS DISTINCT FROM FALSE);";
      return;
    }
    ss << "DELETE FROM " << table << " WHERE (" << m_pk_list
       << ") IN (SELECT " << m_pk_list << " FROM main."
       << quote_duckdb_identifier(m_tmp_table_name)
       << (m_in_order ? ""
                      : " WHERE \"#mdb_delete_flag\" IS DISTINCT FROM FALSE")
       << " GROUP BY " << m_pk_list << ");";
  }
}

/*
  UPDATE t SET id= id + 1: the first row takes the key of the second one. Without
  ORDER BY it is the order of the keys that counts, as in InnoDB, and not the
  one in which DuckDB returns the rows. The old key of a changed row is in the
  row before it.
*/
bool DeltaAppender::takes_key_too_early()
{
  const std::string table= "main." + quote_duckdb_identifier(m_tmp_table_name);
  std::string names;
  for (const auto &name : m_pk_names)
    names+= (names.empty() ? "" : ", ") + quote_duckdb_identifier(name);
  auto rows= [&](const char *flag) {
    return "(SELECT row(" + m_pk_values + ") AS k, \"#mdb_row_no\" AS n, " +
           names + " FROM " + table + " WHERE " + flag +
           "\"#mdb_delete_flag\")";
  };
  auto ret= myduck::duckdb_query(
      *m_con,
      "SELECT next.* EXCLUDE (k, n) FROM " + rows("NOT ") + " taker JOIN " +
          rows("") + " next ON taker.k = next.k" +
          (m_has_order ? " AND taker.n < next.n"
                       : " JOIN " + rows("") +
                             " own ON own.n = taker.n - 1 AND own.k < next.k") +
          " LIMIT 1");
  if (ret->HasError())
  {
    m_last_error= ret->GetError();
    return true;
  }
  auto chunk= ret->Fetch();
  if (!chunk || !chunk->size())
    return false;
  m_last_error= "Constraint Error: Duplicate key \"";
  for (size_t i= 0; i < m_pk_names.size(); i++)
    m_last_error+= (i ? ", " : "") + m_pk_names[i] + ": " +
                   chunk->GetValue(i, 0).ToString();
  m_last_error+= "\": UPDATE gives it to a row before it changes this one";
  return true;
}

/*
  The error of a duplicate key ends the DuckDB transaction. After a SAVEPOINT
  only the statement must fail, so the rows are compared before they are written.
*/
bool DeltaAppender::takes_known_key()
{
  const std::string buffer= "main." + quote_duckdb_identifier(m_tmp_table_name);
  std::string names;
  for (const auto &name : m_pk_names)
    names+= (names.empty() ? "" : ", ") + quote_duckdb_identifier(name);
  auto keys= [&](const std::string &from, const char *where) {
    return "(SELECT row(" + m_pk_values + ") AS k, " + names + " FROM " + from +
           where + ")";
  };
  const std::string added= keys(buffer, " WHERE NOT \"#mdb_delete_flag\"");
  const std::string removed= keys(buffer, " WHERE \"#mdb_delete_flag\"");
  const std::string known= keys(quote_duckdb_identifier(m_schema_name) + "." +
                                    quote_duckdb_identifier(m_table_name),
                                "");
  auto ret= myduck::duckdb_query(
      *m_con, "SELECT n.* EXCLUDE (k) FROM " + added + " n JOIN " + known +
                  " t ON t.k = n.k WHERE n.k NOT IN (SELECT k FROM " + removed +
                  ") UNION ALL SELECT any_value(COLUMNS(* EXCLUDE (k))) FROM " +
                  added + " GROUP BY k HAVING count(*) > 1 LIMIT 1");
  if (ret->HasError())
  {
    m_last_error= ret->GetError();
    return true;
  }
  auto chunk= ret->Fetch();
  if (!chunk || !chunk->size())
    return false;
  m_last_error= "Constraint Error: Duplicate key \"";
  for (size_t i= 0; i < m_pk_names.size(); i++)
    m_last_error+= (i ? ", " : "") + m_pk_names[i] + ": " +
                   chunk->GetValue(i, 0).ToString();
  m_last_error+= "\" violates primary key constraint";
  return true;
}

bool DeltaAppender::flush(bool idempotent_flag,
                          myduck::Savepoints &savepoints)
{
  m_last_error.clear();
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

    if (!m_in_order && m_changes_keys && takes_key_too_early())
      return true;

    if (savepoints.are_set())
    {
      if (m_changes_keys && takes_known_key())
        return true;
      const std::string buffer=
          "main." + quote_duckdb_identifier(m_tmp_table_name);
      const std::string deleted= "\"#mdb_delete_flag\" IS DISTINCT FROM FALSE";
      myduck::RowChange change;
      change.db= m_schema_name;
      change.table= m_table_name;
      change.key= m_pk_columns;
      change.changes= m_has_delete || m_has_update || idempotent_flag;
      if (change.changes)
        change.changed=
            m_by_row_id ? " WHERE t.rowid IN (SELECT \"#mdb_row_id\" FROM " +
                              buffer + " WHERE " + deleted + ")"
                        : " WHERE EXISTS (SELECT 1 FROM " + buffer +
                              " n WHERE " +
                              myduck::same_keys(m_pk_columns, "t", "n") +
                              (m_in_order ? "" : " AND " + deleted) + ")";
      change.adds= m_has_insert;
      if (change.adds)
        change.added= "SELECT " + myduck::list_of(m_pk_columns) + " FROM " +
                      buffer + " WHERE \"#mdb_delete_flag\" IS NOT TRUE";
      if (savepoints.before_change(*m_con, change, m_last_error))
        return true;
    }

    if (m_has_delete || m_has_update || idempotent_flag)
    {
      generateQuery(ss, true);
      auto ret= myduck::duckdb_query(*m_con, ss.str());
      if (ret->HasError())
      {
        m_last_error= ret->GetError();
        return true;
      }
    }

    if (m_has_insert)
    {
      generateQuery(ss, false);
      auto ret= myduck::duckdb_query(*m_con, ss.str());
      if (ret->HasError())
      {
        m_last_error= ret->GetError();
        return true;
      }
    }

    ss.str("");
    ss << "DROP TABLE main." << quote_duckdb_identifier(m_tmp_table_name);
    auto ret= myduck::duckdb_query(*m_con, ss.str());
    if (ret->HasError())
    {
      m_last_error= ret->GetError();
      return true;
    }
  }

  return false;
}

void DeltaAppender::discard()
{
  try
  {
    if (m_appender)
      m_appender->Clear();
  }
  catch (...)
  {
  }
}

void DeltaAppender::cleanup()
{
  try
  {
    if (m_use_tmp_table)
    {
      my_bitmap_free(&m_pk_bitmap);
      if (m_stage || !m_con)
        return;
      std::stringstream ss;
      ss << "DROP TABLE IF EXISTS main." << quote_duckdb_identifier(m_tmp_table_name)
         << ";";
      myduck::duckdb_query(*m_con, ss.str());
    }
  }
  catch (...)
  {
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
    /* One that is written has no buffer any more, also if the next one fails */
    for (auto pair= m_append_infos.begin(); pair != m_append_infos.end();
         pair= m_append_infos.erase(pair))
    {
      if (pair->second->flush(idempotent_flag, m_savepoints))
      {
        error_msg= "DeltaAppender flush failed";
        if (!pair->second->last_error().empty())
          error_msg+= ": " + pair->second->last_error();
        return true;
      }
    }
  }
  catch (std::exception &ex)
  {
    error_msg= appender_error_message(ex, "DeltaAppender flush error");
    return true;
  }
  return false;
}

DeltaAppender *DeltaAppenders::get_appender(std::string &db, std::string &tb,
                                            bool insert_only, bool in_order,
                                            TABLE *table)
{
  auto key= std::make_pair(db, tb);
  auto it= m_append_infos.find(key);
  if (it != m_append_infos.end())
    return it->second.get();

  auto appender= std::make_unique<DeltaAppender>(
      m_con, db, tb, !insert_only || myduck::CdcStage::Active(), in_order);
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
thread_local uint64_t stage_row_counted= 0;
thread_local unsigned stage_worker= 0;
thread_local uint64_t stage_generation= 0;
thread_local uint64_t stage_row= 0;
thread_local bool stage_merge= false;
thread_local uint64_t stage_merge_first= 0;
thread_local uint64_t stage_merge_last= 0;
std::mutex stage_mutex;
std::map<uint64_t, StageTargets> stage_targets;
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
  try
  {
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
          *connection, "INSERT INTO " + keys + " (" + pk_list + ") SELECT DISTINCT " + pk_list +
                           " FROM cdc_stage.main." + quote_duckdb_identifier(stage));
      if (added->HasError())
      {
        retention.broken= true;
        return;
      }
      if (auto chunk= added->Fetch())
        if (chunk->size() == 1)
        {
          auto val= chunk->GetValue(0, 0);
          const uint64_t count= val.IsNull() ? 0 : val.GetValue<int64_t>();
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
          auto val= chunk->GetValue(0, 0);
          const uint64_t bytes= val.IsNull() ? 0 : val.GetValue<int64_t>();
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
  catch (...)
  {
    retention.broken= true;
  }
}

bool DropStageTables(duckdb::Connection &connection,
                     std::vector<std::string> names, std::string &error, bool all= false)
{
  auto begun= connection.Query("BEGIN TRANSACTION");
  if (begun->HasError())
  {
    error= begun->GetError();
    return true;
  }
  if (ClaimStageCatalog(connection, error))
    return true;
  if (all)
  {
    auto listed= connection.Query("SELECT table_name FROM duckdb_tables() WHERE "
                                  "database_name='cdc_stage' AND schema_name='main'");
    if (listed->HasError())
    {
      error= listed->GetError();
      return true;
    }
    while (auto chunk= listed->Fetch())
      for (size_t row= 0; row < chunk->size(); ++row)
        names.push_back(chunk->GetValue(0, row).ToString());
  }
  for (const auto &name : names)
  {
    auto dropped= connection.Query("DROP TABLE IF EXISTS cdc_stage.main." + quote_duckdb_identifier(name));
    if (dropped->HasError())
    {
      error= dropped->GetError();
      return true;
    }
  }
  auto committed= connection.Query("COMMIT");
  if (committed->HasError())
    error= committed->GetError();
  return committed->HasError();
}
}

void CdcStage::SetWorker(bool active, unsigned worker, uint64_t base,
                         uint64_t generation)
{
  stage_active= active;
  stage_worker= worker;
  stage_generation= generation;
  stage_row= base;
  stage_row_counted= base;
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
  const uint64_t staged= stage_row > stage_row_counted ? stage_row - stage_row_counted : 0;
  stage_row_counted+= staged;
  dt_stage_counters.StageRows(generation, staged);
  for (const auto &present : target.tables)
    if (present == stage_table)
      return;
  target.tables.push_back(stage_table);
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

static std::string ErrorKind(const char *phase, const duckdb::ErrorData &error)
{
  return std::string(phase) + ": " + duckdb::Exception::ExceptionTypeToString(error.Type()) + " error";
}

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
    error= ErrorKind("create stage table", created->GetErrorObject());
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
    error= ErrorKind("materialize rows", duckdb::ErrorData(e));
    return true;
  }
  return false;
}

using RowGroup= std::pair<const StageRows *, uint32_t>;

struct RowsPlan
{
  std::string schema, table, pk_list, target, keys_name, keys_table, match;
  std::vector<std::shared_ptr<StageRows>> rows;
  std::map<RowGroup, std::vector<duckdb::sel_t>> inserts;
  uint64_t keys= 0;
};

struct MergeTally
{
  uint64_t rows_deleted= 0;
  uint64_t rows_deleted_unknown= 0;
  uint64_t rows_inserted= 0;
  uint64_t stage_rows_in= 0;
  uint64_t dedup_cross_hits= 0;
};

static bool PrepareRows(duckdb::Connection &side, const std::string &schema, const std::string &table,
                        const std::string &pk_list, std::vector<std::shared_ptr<StageRows>> rows,
                        RowsPlan &plan, MergeTally &tally, std::string &error)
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
  std::unordered_map<std::string_view, Winner> winners;
  PhaseTimer selection(dt_stage_counters.selection_us);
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
        auto placed= winners.try_emplace(std::string_view(stage->keys[cursor++]));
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
  tally.stage_rows_in+= input_rows;
  tally.dedup_cross_hits+= cross_hits;
  std::map<RowGroup, std::vector<duckdb::sel_t>> deletes;
  for (const auto &entry : winners)
  {
    const auto &winner= entry.second;
    deletes[{winner.rows, winner.chunk}].push_back(static_cast<duckdb::sel_t>(winner.row));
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
  if (deletes.empty())
    return false;
  plan.keys_name= "k_" + std::to_string(++stage_keys_counter);
  plan.keys_table= "cdc_stage.main." + quote_duckdb_identifier(plan.keys_name);
  PhaseTimer keys_create(dt_stage_counters.keys_create_us);
  auto created= myduck::duckdb_query(side, "CREATE TABLE " + plan.keys_table + " AS SELECT " + pk_list +
                                               " FROM " + plan.target + " LIMIT 0");
  keys_create.Stop();
  if (created->HasError())
  {
    error= ErrorKind("create keys", created->GetErrorObject());
    return true;
  }
  PhaseTimer keys_fill(dt_stage_counters.keys_fill_us);
  try
  {
    duckdb::Appender appender(side, duckdb::Identifier("cdc_stage"), duckdb::Identifier("main"),
                              duckdb::Identifier(plan.keys_name));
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
    appender.Close();
  }
  catch (const std::exception &e)
  {
    error= ErrorKind("fill keys", duckdb::ErrorData(e));
    return true;
  }
  keys_fill.Stop();
  return false;
}

static int64_t StatementRows(duckdb::QueryResult &result)
{
  if (result.HasError())
    return -1;
  auto chunk= result.Fetch();
  if (!chunk || chunk->size() == 0)
    return -1;
  return chunk->GetValue(0, 0).GetValue<int64_t>();
}

static void AccountStatementRows(duckdb::QueryResult &result, uint64_t &rows, uint64_t *unknown)
{
  const int64_t counted= StatementRows(result);
  if (counted >= 0)
    rows+= uint64_t(counted);
  else if (unknown)
    ++*unknown;
}

static bool ApplyRows(duckdb::Connection &connection, duckdb::Connection &side, RowsPlan &plan, MergeTally &tally,
                      std::string &error)
{
  if (!plan.keys_table.empty())
  {
    PhaseTimer deleted(dt_stage_counters.delete_us);
    auto removed= myduck::duckdb_query(connection, "DELETE FROM " + plan.target + " AS t WHERE EXISTS (SELECT 1 FROM " +
                                                       plan.keys_table + " AS k WHERE " + plan.match + ")");
    deleted.Stop();
    PhaseTimer dropped_timer(dt_stage_counters.keys_drop_us);
    auto dropped= myduck::duckdb_query(side, "DROP TABLE IF EXISTS " + plan.keys_table);
    dropped_timer.Stop();
    if (removed->HasError())
    {
      error= ErrorKind("delete", removed->GetErrorObject());
      return true;
    }
    AccountStatementRows(*removed, tally.rows_deleted, &tally.rows_deleted_unknown);
    if (dropped->HasError())
    {
      error= ErrorKind("drop keys", dropped->GetErrorObject());
      return true;
    }
    plan.keys_table.clear();
  }
  if (plan.inserts.empty())
    return false;
#ifdef DUCKDB_CDC_TEST_HOOKS
  sql_print_information("DuckDB CDC test: inserting winners of %s.%s", plan.schema.c_str(), plan.table.c_str());
#endif
  uint64_t inserted= 0;
  for (const auto &group : plan.inserts)
    inserted+= group.second.size();
  PhaseTimer inserted_timer(dt_stage_counters.insert_us);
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
    error= ErrorKind("inserts", duckdb::ErrorData(e));
    return true;
  }
  inserted_timer.Stop();
  tally.rows_inserted+= inserted;
  return false;
}

static void DropKeysTables(duckdb::Connection &side, const std::map<std::pair<std::string, std::string>, RowsPlan> &plans)
{
  for (const auto &plan : plans)
    if (!plan.second.keys_table.empty())
      myduck::duckdb_query(side, "DROP TABLE IF EXISTS " + plan.second.keys_table);
}

static bool ByteKeyList(duckdb::Connection &connection, const std::string &target, const std::string &pk_list,
                        std::string &keys, std::string &error)
{
  auto shape= myduck::duckdb_query(connection, "SELECT " + pk_list + " FROM " + target + " LIMIT 0");
  if (shape->HasError())
  {
    error= ErrorKind("key types", shape->GetErrorObject());
    return true;
  }
  keys.clear();
  for (duckdb::idx_t column= 0; column < shape->ColumnCount(); ++column)
  {
    if (!keys.empty())
      keys+= ", ";
    const std::string quoted= quote_duckdb_identifier(shape->ColumnName(column).GetIdentifierName());
    keys+= shape->GetTypes()[column].id() == duckdb::LogicalTypeId::VARCHAR ? "encode(" + quoted + ")" : quoted;
  }
  return false;
}

static bool ApplyMaterialized(duckdb::Connection &connection, const std::string &schema,
                              const std::string &table, const MergeTarget &target, MergeTally &tally,
                              std::string &error)
{
  const std::string name= quote_duckdb_identifier(schema) + "." + quote_duckdb_identifier(table);
  std::string key_list;
  if (ByteKeyList(connection, name, target.pk_list, key_list, error))
    return true;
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
  PhaseTimer deleted(dt_stage_counters.delete_us);
  auto removed= myduck::duckdb_query(
      connection, "DELETE FROM " + name + " WHERE (" + key_list +
                      ") IN (SELECT " + key_list + " FROM (" + keys +
                      ") GROUP BY " + key_list + ")");
  deleted.Stop();
  if (removed->HasError())
  {
    error= ErrorKind("delete", removed->GetErrorObject());
    return true;
  }
  PhaseTimer inserted(dt_stage_counters.insert_us);
  auto added= myduck::duckdb_query(
      connection,
      "INSERT INTO " + name + " SELECT " + target.col_list + " FROM (" +
          rows + ") QUALIFY ROW_NUMBER() OVER (PARTITION BY " +
          key_list +
          " ORDER BY \"#mdb_batch_no\" DESC, \"#mdb_row_no\" DESC) = 1 AND NOT "
          "\"#mdb_delete_flag\"");
  inserted.Stop();
  if (added->HasError())
  {
    error= ErrorKind("inserts", added->GetErrorObject());
    return true;
  }
  AccountStatementRows(*removed, tally.rows_deleted, &tally.rows_deleted_unknown);
  AccountStatementRows(*added, tally.rows_inserted, nullptr);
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
  const uint64_t staged= dt_stage_counters.TakeStageRows(first, last);
  std::shared_ptr<duckdb::Connection> side;
  std::map<std::pair<std::string, std::string>, RowsPlan> plans;
  MergeTally tally;
  uint64_t rows_targets= 0, table_targets= 0;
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
                        plans[entry.first], tally, error))
          return true;
        continue;
      }
      for (const auto &rows : target.rows)
      {
        std::string materialized;
        {
          PhaseTimer materialized_timer(dt_stage_counters.materialize_us);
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
    for (auto &entry : targets)
    {
      auto planned= plans.find(entry.first);
      if (planned != plans.end())
      {
        ++rows_targets;
        if (ApplyRows(connection, *side, planned->second, tally, error))
          return true;
        continue;
      }
      ++table_targets;
      if (ApplyMaterialized(connection, entry.first.first, entry.first.second, entry.second, tally, error))
        return true;
    }
    return false;
  }();
  if (failed && side)
    DropKeysTables(*side, plans);
  dt_stage_counters.flush_stage_rows.store(staged, std::memory_order_relaxed);
  uint64_t keys= 0;
  for (const auto &plan : plans)
    keys+= plan.second.keys;
  dt_stage_counters.flush_keys.store(keys, std::memory_order_relaxed);
  if (failed)
    return true;
  auto &counters= dt_stage_counters;
  counters.flush_keys_total.fetch_add(keys, std::memory_order_relaxed);
  counters.stage_rows.fetch_add(staged, std::memory_order_relaxed);
  counters.merge_rows_targets.fetch_add(rows_targets, std::memory_order_relaxed);
  counters.merge_table_targets.fetch_add(table_targets, std::memory_order_relaxed);
  counters.rows_deleted.fetch_add(tally.rows_deleted, std::memory_order_relaxed);
  counters.rows_deleted_unknown.fetch_add(tally.rows_deleted_unknown, std::memory_order_relaxed);
  counters.rows_inserted.fetch_add(tally.rows_inserted, std::memory_order_relaxed);
  counters.stage_rows_in.fetch_add(tally.stage_rows_in, std::memory_order_relaxed);
  counters.dedup_cross_hits.fetch_add(tally.dedup_cross_hits, std::memory_order_relaxed);
  return false;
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
  dt_stage_counters.TakeStageRows(first, last);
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
        PhaseTimer retained(dt_stage_counters.retention_materialize_us);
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
  return DropStageTables(*connection, std::move(names), error);
}

bool CdcStage::ClearAll(std::string &error)
{
  dt_stage_counters.TakeStageRows(0, UINT64_MAX);
  {
    std::lock_guard<std::mutex> guard(stage_mutex);
    stage_targets.clear();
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
  return DropStageTables(*connection, {}, error, true);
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
  try
  {
    auto connection= DuckdbManager::CreateConnection();
    if (!connection)
      return;
    std::string ignored;
    DropStageTables(*connection, {keys_table}, ignored);
  }
  catch (...)
  {
  }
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
  try
  {
    auto connection= DuckdbManager::CreateConnection();
    if (!connection)
      return;
    std::string ignored;
    DropStageTables(*connection, std::move(names), ignored);
  }
  catch (...)
  {
  }
}

}
