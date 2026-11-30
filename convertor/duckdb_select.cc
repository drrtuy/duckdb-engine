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

#include "duckdb_select.h"

#include <algorithm>
#include <cctype>

#include <my_global.h>
#include "my_time.h"
#include "sql_class.h"
#include "sql_time.h"
#include "tztime.h"

#include "ddl_convertor.h"
#include "duckdb_timezone.h"
#include "duckdb/common/types/time.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/common/types/date.hpp"

/**
  Store a temporal value, used for temporal type field like DATE, DATETIME,
  TIMESTAMP, TIME.
  @param field            the field to store value
  @param ltime            the time value to be stored in field
*/
static void store_field_temporal_value(Field *field, MYSQL_TIME *ltime)
{
  field->store_time(ltime);
}

/**
  Convert a DuckDB value to a string for MariaDB string-like fields.
*/
static duckdb::string duckdb_value_as_string(const duckdb::Value &value)
{
  if (value.type().InternalType() == duckdb::PhysicalType::VARCHAR)
    return value.GetValueUnsafe<duckdb::string>();
  return value.ToString();
}

/**
  Convert a DuckDB TIME value to MYSQL_TIME without DuckDB's string cast.
  physical INT64 and build MYSQL_TIME here instead.
*/
static void store_duckdb_time_in_mysql_format(Field *field, duckdb::Value &value)
{
  MYSQL_TIME tm;
  set_zero_time(&tm, MYSQL_TIMESTAMP_TIME);

  const duckdb::LogicalTypeId type_id= value.type().id();
  if (type_id == duckdb::LogicalTypeId::TIME ||
      type_id == duckdb::LogicalTypeId::TIME_NS)
  {
    int64_t micros;
    if (type_id == duckdb::LogicalTypeId::TIME_NS)
      micros= value.GetValueUnsafe<duckdb::dtime_ns_t>().value / 1000;
    else
      micros= value.GetValueUnsafe<duckdb::dtime_t>().value;
    if (micros < 0)
    {
      tm.neg= 1;
      micros= (micros == LONGLONG_MIN) ? LONGLONG_MAX : -micros;
    }
    const int64_t max_micros=
        (int64_t) TIME_MAX_VALUE_SECONDS * 1000000LL + TIME_MAX_SECOND_PART;
    if (micros > max_micros)
      micros= max_micros;
    calc_time_from_sec(&tm, (ulong) (micros / 1000000LL), (ulong) (micros % 1000000LL));
  }
  else
  {
    auto str= duckdb_value_as_string(value);
    MYSQL_TIME_STATUS status;
    my_time_status_init(&status);
    str_to_DDhhmmssff(str.c_str(), str.size(), &tm, TIME_MAX_HOUR, &status);
  }
  store_field_temporal_value(field, &tm);
}

/**
  Store a duckdb value in a field of mysql format.
  @param field            the field to store value
  @param value            the value to be stored
  @param thd              the thread handle
*/
void store_duckdb_field_in_mysql_format(Field *field, duckdb::Value &value,
                                        THD *thd)
{
  if (value.IsNull())
  {
    field->set_default();
    if (field->real_maybe_null())
      field->set_null();
  }
  else
  {
    field->set_notnull();
    switch (field->type())
    {
    case MYSQL_TYPE_TINY_BLOB:
    case MYSQL_TYPE_MEDIUM_BLOB:
    case MYSQL_TYPE_LONG_BLOB:
    case MYSQL_TYPE_BLOB:
    case MYSQL_TYPE_GEOMETRY:
    case MYSQL_TYPE_BIT: {
      auto str= duckdb_value_as_string(value);
      auto varchar= str.c_str();
      auto varchar_len= str.size();
      field->store(varchar, varchar_len, &my_charset_bin);
      break;
    }
    case MYSQL_TYPE_VARCHAR:
    case MYSQL_TYPE_STRING:
    case MYSQL_TYPE_VAR_STRING: {
      if (is_uuid_field(field))
      {
        auto str= duckdb_value_as_string(value);
        field->store(str.c_str(), str.size(), system_charset_info);
        break;
      }
      if (field->has_charset())
      {
        DBUG_ASSERT(field->charset() != &my_charset_bin);
        auto str= duckdb_value_as_string(value);
        auto varchar= str.c_str();
        auto varchar_len= str.size();
        field->store(varchar, varchar_len, field->charset());
        break;
      }
      else
      {
        auto str= duckdb_value_as_string(value);
        auto varchar= str.c_str();
        auto varchar_len= str.size();
        field->store(varchar, varchar_len, &my_charset_bin);
        break;
      }
    }
    case MYSQL_TYPE_NULL:
    case MYSQL_TYPE_DECIMAL:
    case MYSQL_TYPE_ENUM:
    case MYSQL_TYPE_SET:
    case MYSQL_TYPE_NEWDECIMAL: {
      auto str= duckdb_value_as_string(value);
      auto varchar= str.c_str();
      auto varchar_len= str.size();
      field->store(varchar, varchar_len, system_charset_info);
      break;
    }
    case MYSQL_TYPE_TINY: {
      int64_t v= value.GetValue<int64_t>();
      field->store(v, field->is_unsigned());
      break;
    }
    case MYSQL_TYPE_YEAR:
    case MYSQL_TYPE_SHORT: {
      int64_t v= value.GetValue<int64_t>();
      field->store(v, field->is_unsigned());
      break;
    }
    case MYSQL_TYPE_INT24:
    case MYSQL_TYPE_LONG: {
      int64_t v= value.GetValue<int64_t>();
      field->store(v, field->is_unsigned());
      break;
    }
    case MYSQL_TYPE_LONGLONG: {
      int64_t v;
      if (field->is_unsigned())
      {
        v= value.GetValue<uint64_t>();
      }
      else
      {
        v= value.GetValue<int64_t>();
      }
      field->store(v, field->is_unsigned());
      break;
    }
    case MYSQL_TYPE_FLOAT: {
      float v= value.GetValue<float>();
      field->store(v);
      break;
    }
    case MYSQL_TYPE_DOUBLE: {
      double v= value.GetValue<double>();
      field->store(v);
      break;
    }
    case MYSQL_TYPE_DATE:
    case MYSQL_TYPE_NEWDATE: {
      if (value.type().id() == duckdb::LogicalTypeId::TIMESTAMP_TZ)
      {
        myduck::store_epoch_us(
            thd, field, value.GetValueUnsafe<duckdb::timestamp_tz_t>().value);
        break;
      }
      /*
        DuckDB date_t stores days since 1970-01-01.
        Convert to MYSQL_TIME via val_str and store_time.
      */
      auto str= duckdb_value_as_string(value);
      MYSQL_TIME tm;
      MYSQL_TIME_STATUS status;
      my_time_status_init(&status);
      str_to_datetime_or_date(str.c_str(), str.size(), &tm, 0, &status);
      store_field_temporal_value(field, &tm);
      break;
    }
    case MYSQL_TYPE_DATETIME:
    case MYSQL_TYPE_DATETIME2: {
      if (value.type().id() == duckdb::LogicalTypeId::TIMESTAMP_TZ)
      {
        myduck::store_epoch_us(
            thd, field, value.GetValueUnsafe<duckdb::timestamp_tz_t>().value);
        break;
      }
      auto str= duckdb_value_as_string(value);
      MYSQL_TIME tm;
      MYSQL_TIME_STATUS status;
      my_time_status_init(&status);
      str_to_datetime_or_date(str.c_str(), str.size(), &tm, 0, &status);
      store_field_temporal_value(field, &tm);
      break;
    }
    case MYSQL_TYPE_TIMESTAMP:
    case MYSQL_TYPE_TIMESTAMP2: {
      /*
        A TIMESTAMPTZ is an instant; its string form is in UTC, which
        str_to_datetime would take as session wall-clock time.
      */
      if (value.type().id() == duckdb::LogicalTypeId::TIMESTAMP_TZ)
      {
        myduck::store_epoch_us(
            thd, field, value.GetValueUnsafe<duckdb::timestamp_tz_t>().value);
        break;
      }
      auto str= duckdb_value_as_string(value);
      MYSQL_TIME tm;
      MYSQL_TIME_STATUS status;
      my_time_status_init(&status);
      str_to_datetime_or_date(str.c_str(), str.size(), &tm, 0, &status);
      store_field_temporal_value(field, &tm);
      break;
    }
    case MYSQL_TYPE_TIME:
    case MYSQL_TYPE_TIME2:
      store_duckdb_time_in_mysql_format(field, value);
      break;
    default:
      /* TODO: no support */
      DBUG_ASSERT(0);
      break;
    }
  }
}

void DuckdbChunkReader::reset(duckdb::DataChunk &chunk)
{
  m_chunk= &chunk;
  size_t n= chunk.ColumnCount();
  m_formats.resize(n);
  for (size_t i= 0; i < n; i++)
    chunk.data[i].ToUnifiedFormat(chunk.size(), m_formats[i]);
  m_plans.resize(n);
}

static bool duckdb_is_ascii(const char *s, size_t n)
{
  size_t i= 0;
  for (; i + 8 <= n; i+= 8)
  {
    uint64_t w;
    memcpy(&w, s + i, sizeof(w));
    if (w & 0x8080808080808080ULL)
      return false;
  }
  for (; i < n; i++)
    if ((unsigned char) s[i] & 0x80)
      return false;
  return true;
}

DuckdbChunkReader::ColumnKind DuckdbChunkReader::column_kind(Field *field,
                                                             size_t col) const
{
  if (m_chunk->data[col].GetType().id() != duckdb::LogicalTypeId::VARCHAR ||
      !field->has_charset() || is_uuid_field(field) ||
      field->compression_method())
    return ColumnKind::GENERIC;
  CHARSET_INFO *cs= field->charset();
  if (cs->mbminlen != 1 || (cs->state & MY_CS_NONASCII))
    return ColumnKind::GENERIC;
  const Type_handler *th= field->type_handler();
  if (th == &type_handler_string)
    return ColumnKind::CHAR_TEXT;
  if (th == &type_handler_varchar)
    return ColumnKind::VARCHAR_TEXT;
  return ColumnKind::GENERIC;
}

bool DuckdbChunkReader::store_text(Field *field, ColumnKind kind,
                                   const duckdb::string_t &str)
{
  const char *data= str.GetData();
  size_t len= str.GetSize();
  if (len > field->char_length() || !duckdb_is_ascii(data, len))
    return false;
  field->set_notnull();
  if (kind == ColumnKind::CHAR_TEXT)
  {
    memcpy(field->ptr, data, len);
    if (len < field->field_length)
      field->charset()->fill((char *) field->ptr + len,
                             field->field_length - len,
                             field->charset()->pad_char);
    return true;
  }
  Field_varstring *vf= static_cast<Field_varstring *>(field);
  if (vf->length_bytes == 1)
    *field->ptr= (uchar) len;
  else
    int2store(field->ptr, (uint16) len);
  memcpy(field->ptr + vf->length_bytes, data, len);
  return true;
}

static bool duckdb_int_value(duckdb::LogicalTypeId id,
                             const duckdb::UnifiedVectorFormat &f,
                             duckdb::idx_t idx, int64_t &v)
{
  switch (id)
  {
  case duckdb::LogicalTypeId::TINYINT:
    v= duckdb::UnifiedVectorFormat::GetData<int8_t>(f)[idx];
    return true;
  case duckdb::LogicalTypeId::SMALLINT:
    v= duckdb::UnifiedVectorFormat::GetData<int16_t>(f)[idx];
    return true;
  case duckdb::LogicalTypeId::INTEGER:
    v= duckdb::UnifiedVectorFormat::GetData<int32_t>(f)[idx];
    return true;
  case duckdb::LogicalTypeId::BIGINT:
    v= duckdb::UnifiedVectorFormat::GetData<int64_t>(f)[idx];
    return true;
  case duckdb::LogicalTypeId::UTINYINT:
    v= duckdb::UnifiedVectorFormat::GetData<uint8_t>(f)[idx];
    return true;
  case duckdb::LogicalTypeId::USMALLINT:
    v= duckdb::UnifiedVectorFormat::GetData<uint16_t>(f)[idx];
    return true;
  case duckdb::LogicalTypeId::UINTEGER:
    v= duckdb::UnifiedVectorFormat::GetData<uint32_t>(f)[idx];
    return true;
  default:
    return false;
  }
}

void DuckdbChunkReader::store(Field *field, size_t col, size_t row, THD *thd)
{
  const duckdb::UnifiedVectorFormat &f= m_formats[col];
  duckdb::idx_t idx= f.sel->get_index(row);
  if (!f.validity.RowIsValid(idx))
  {
    field->set_default();
    if (field->real_maybe_null())
      field->set_null();
    return;
  }
  ColumnPlan &plan= m_plans[col];
  duckdb::LogicalTypeId id= m_chunk->data[col].GetType().id();
  if (plan.field != field || plan.type != id)
  {
    plan.field= field;
    plan.type= id;
    plan.kind= column_kind(field, col);
  }
  if (plan.kind != ColumnKind::GENERIC &&
      store_text(field, plan.kind,
                 duckdb::UnifiedVectorFormat::GetData<duckdb::string_t>(f)[idx]))
    return;
  switch (field->type())
  {
  case MYSQL_TYPE_TINY_BLOB:
  case MYSQL_TYPE_MEDIUM_BLOB:
  case MYSQL_TYPE_LONG_BLOB:
  case MYSQL_TYPE_BLOB:
  case MYSQL_TYPE_GEOMETRY:
  case MYSQL_TYPE_BIT:
  case MYSQL_TYPE_VARCHAR:
  case MYSQL_TYPE_STRING:
  case MYSQL_TYPE_VAR_STRING: {
    if ((id != duckdb::LogicalTypeId::VARCHAR &&
         id != duckdb::LogicalTypeId::BLOB) ||
        is_uuid_field(field))
      break;
    const duckdb::string_t &str=
        duckdb::UnifiedVectorFormat::GetData<duckdb::string_t>(f)[idx];
    bool text= field->type() == MYSQL_TYPE_VARCHAR ||
               field->type() == MYSQL_TYPE_STRING ||
               field->type() == MYSQL_TYPE_VAR_STRING;
    field->set_notnull();
    field->store(str.GetData(), str.GetSize(),
                 text && field->has_charset() ? field->charset()
                                              : &my_charset_bin);
    return;
  }
  case MYSQL_TYPE_TINY:
  case MYSQL_TYPE_SHORT:
  case MYSQL_TYPE_YEAR:
  case MYSQL_TYPE_INT24:
  case MYSQL_TYPE_LONG:
  case MYSQL_TYPE_LONGLONG: {
    int64_t v;
    if (field->type() == MYSQL_TYPE_LONGLONG && field->is_unsigned())
    {
      if (id == duckdb::LogicalTypeId::UBIGINT)
        v= (int64_t) duckdb::UnifiedVectorFormat::GetData<uint64_t>(f)[idx];
      else if (id == duckdb::LogicalTypeId::BIGINT ||
               id == duckdb::LogicalTypeId::INTEGER ||
               id == duckdb::LogicalTypeId::SMALLINT ||
               id == duckdb::LogicalTypeId::TINYINT ||
               !duckdb_int_value(id, f, idx, v))
        break;
    }
    else if (!duckdb_int_value(id, f, idx, v))
      break;
    field->set_notnull();
    field->store(v, field->is_unsigned());
    return;
  }
  case MYSQL_TYPE_DOUBLE: {
    double v;
    if (id == duckdb::LogicalTypeId::DOUBLE)
      v= duckdb::UnifiedVectorFormat::GetData<double>(f)[idx];
    else if (id == duckdb::LogicalTypeId::FLOAT)
      v= duckdb::UnifiedVectorFormat::GetData<float>(f)[idx];
    else
      break;
    field->set_notnull();
    field->store(v);
    return;
  }
  case MYSQL_TYPE_FLOAT: {
    if (id != duckdb::LogicalTypeId::FLOAT)
      break;
    float v= duckdb::UnifiedVectorFormat::GetData<float>(f)[idx];
    field->set_notnull();
    field->store(v);
    return;
  }
  case MYSQL_TYPE_DATE:
  case MYSQL_TYPE_NEWDATE: {
    if (id != duckdb::LogicalTypeId::DATE)
      break;
    duckdb::date_t d= duckdb::UnifiedVectorFormat::GetData<duckdb::date_t>(f)[idx];
    if (!d.IsFinite())
      break;
    int32_t y, m, dd;
    duckdb::Date::Convert(d, y, m, dd);
    if (y < 1 || y > 9999)
      break;
    MYSQL_TIME tm;
    memset(&tm, 0, sizeof(tm));
    tm.year= y;
    tm.month= m;
    tm.day= dd;
    tm.time_type= MYSQL_TIMESTAMP_DATE;
    field->set_notnull();
    store_field_temporal_value(field, &tm);
    return;
  }
  case MYSQL_TYPE_DATETIME:
  case MYSQL_TYPE_DATETIME2: {
    if (id != duckdb::LogicalTypeId::TIMESTAMP)
      break;
    duckdb::timestamp_t ts=
        duckdb::UnifiedVectorFormat::GetData<duckdb::timestamp_t>(f)[idx];
    if (!ts.IsFinite())
      break;
    duckdb::date_t d;
    duckdb::dtime_t t;
    duckdb::Timestamp::Convert(ts, d, t);
    int32_t y, m, dd, hh, mi, ss, us;
    duckdb::Date::Convert(d, y, m, dd);
    if (y < 1 || y > 9999)
      break;
    duckdb::Time::Convert(t, hh, mi, ss, us);
    MYSQL_TIME tm;
    memset(&tm, 0, sizeof(tm));
    tm.year= y;
    tm.month= m;
    tm.day= dd;
    tm.hour= hh;
    tm.minute= mi;
    tm.second= ss;
    tm.second_part= us;
    tm.time_type= MYSQL_TIMESTAMP_DATETIME;
    field->set_notnull();
    store_field_temporal_value(field, &tm);
    return;
  }
  default:
    break;
  }
  duckdb::Value value= m_chunk->GetValue(col, row);
  store_duckdb_field_in_mysql_format(field, value, thd);
}

