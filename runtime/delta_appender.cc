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
#include "duckdb_query.h"
#include "duckdb_config.h"
#include "ddl_convertor.h"
#include "duckdb_timezone.h"
#include "duckdb_handler_errors.h"
#include "my_decimal.h"

#include "duckdb/common/constants.hpp"
#include "duckdb/common/hugeint.hpp"
#include "duckdb/common/types/decimal.hpp"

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

bool DeltaAppender::compute_boundary()
{
  std::string sql= "SELECT max(rowid) FROM " +
                   quote_duckdb_identifier(m_schema_name) + "." +
                   quote_duckdb_identifier(m_table_name) +
                   " WHERE rowid >= " + std::to_string(duckdb::MAX_ROW_ID);
  auto ret= myduck::duckdb_query(*m_con, sql);
  if (ret->HasError())
  {
    sql_print_error("DuckDB: DeltaAppender query failed on %s.%s: %s",
                    m_schema_name.c_str(), m_table_name.c_str(),
                    ret->GetError().c_str());
    m_last_error= ret->GetError();
    return true;
  }
  duckdb::Value v= ret->Collection().GetValue(0, 0);
  m_boundary= v.IsNull() ? duckdb::MAX_ROW_ID : v.GetValue<int64_t>() + 1;
  return false;
}

void DeltaAppender::txn_mark()
{
  m_mark.row_count= m_row_count;
  m_mark.buffered= m_buffered;
  m_mark.expected_deletes= m_expected_deletes;
  m_mark.simple= m_simple;
  m_mark.has_insert= m_has_insert;
  m_mark.has_update= m_has_update;
  m_mark.has_delete= m_has_delete;
  m_mark.lit_keys= m_lit_keys.size();
  m_mark.delete_keys= m_delete_keys.size();
  m_undo.clear();
}

bool DeltaAppender::txn_touched() const
{
  return m_row_count != m_mark.row_count || !m_undo.empty();
}

bool DeltaAppender::txn_rollback()
{
  if (!txn_touched())
    return false;
  if (m_appender && m_row_count != m_mark.row_count)
    return true;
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
  m_lit_keys.clear();
  m_delete_keys.clear();
  m_key_state.clear();
  m_undo.clear();
  m_mark= TxnMark();
}

bool DeltaAppender::insertion_order_kept() const
{
  duckdb::Value v;
  if (!m_con->context->TryGetCurrentSetting("preserve_insertion_order", v) ||
      v.IsNull())
    return false;
  return v.GetValue<bool>();
}

bool DeltaAppender::reusable(TABLE *table, bool use_tmp_table) const
{
  const LEX_CUSTRING &v= table->s->tabledef_version;
  return m_use_tmp_table == use_tmp_table && !m_def_version.empty() &&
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
    note_key(std::move(vals), false);
  }

  try
  {
    m_appender->BeginRow();

    for (uint i= 0; i < table->s->fields; i++)
    {
      int ret= append_mysql_field(table->field[i], blob_type_map);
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
  return (append_row_delete(table, trx_no, old_row) ||
          append_row_insert(table, trx_no, nullptr))
             ? HA_DUCKDB_APPEND_ERROR
             : 0;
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
    }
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

bool DeltaAppender::delete_key_chunks(const std::vector<std::string> &keys,
                                      const std::string &cond, int64_t *count)
{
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

bool DeltaAppender::count_existing_inserts(uint64_t &dup_rows)
{
  dup_rows= 0;
  if (m_lit_pk_field < 0)
    return false;
  std::vector<std::string> keys;
  for (auto &kv : m_key_state)
    if (!kv.second.first_del && kv.second.n_ins)
      keys.push_back(kv.first.substr(1));
  if (keys.empty())
    return false;
  std::string cond= m_direct && m_boundary
                        ? " AND rowid < " + std::to_string(m_boundary)
                        : "";
  const size_t chunk= 10000;
  for (size_t i= 0; i < keys.size(); i+= chunk)
  {
    std::string sql= "SELECT count(*) FROM " +
                     quote_duckdb_identifier(m_schema_name) + "." +
                     quote_duckdb_identifier(m_table_name) + " WHERE " +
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
    if (run_query(sql, &n))
      return true;
    dup_rows+= static_cast<uint64_t>(n);
  }
  return false;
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
  m_appender->Flush();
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

bool DeltaAppender::flush(bool idempotent_flag, uint64_t &missing_rows,
                          bool strict_dup, uint64_t *dup_rows)
{
  missing_rows= 0;
  if (!m_row_count)
    return false;

  if (strict_dup && !idempotent_flag && m_use_tmp_table)
  {
    uint64_t dups= 0;
    if (count_existing_inserts(dups))
      return true;
    if (dups)
    {
      if (dup_rows)
        *dup_rows+= dups;
      m_last_error= "a replicated insert found an existing primary key";
      return false;
    }
  }

  if (m_direct)
  {
    if (flush_direct(idempotent_flag, missing_rows))
      return true;
    reset_cycle();
    return false;
  }

  m_appender->Flush();
  if (m_use_tmp_table)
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
  if (m_appender)
    m_appender->Clear();
  reset_cycle();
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
                               uint64_t *missing_rows, bool strict_dup,
                               uint64_t *dup_rows)
{
  try
  {
    for (auto &pair : m_append_infos)
    {
      uint64_t missing= 0;
      uint64_t dups= 0;
      bool failed= pair.second->flush(idempotent_flag, missing, strict_dup,
                                      &dups);
      if (dups)
      {
        sql_print_error("DuckDB: %llu replicated insert(s) into %s.%s found an "
                        "existing primary key",
                        (unsigned long long) dups, pair.first.first.c_str(),
                        pair.first.second.c_str());
        if (dup_rows)
          *dup_rows+= dups;
        return false;
      }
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

DeltaAppender *DeltaAppenders::get_appender(std::string &db, std::string &tb,
                                            bool insert_only, TABLE *table)
{
  auto key= std::make_pair(db, tb);
  auto it= m_append_infos.find(key);
  if (it != m_append_infos.end())
  {
    if (!it->second->idle() || it->second->reusable(table, !insert_only))
      return it->second.get();
    it->second->discard();
    m_append_infos.erase(it);
    m_epoch= next_epoch();
  }

  auto appender= std::make_unique<DeltaAppender>(m_con, db, tb, !insert_only);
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
