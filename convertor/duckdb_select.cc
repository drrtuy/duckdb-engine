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
#include <cmath>
#include "my_time.h"
#include "sql_class.h"
#include "sql_time.h"
#include "tztime.h"

#include "ddl_convertor.h"
#include "duckdb_timezone.h"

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

/** GetValue() of a DECIMAL goes through DOUBLE and would lose digits */
static duckdb::Value whole_number(const duckdb::Value &value)
{
  return value.type().id() == duckdb::LogicalTypeId::DECIMAL
             ? value.DefaultCastAs(duckdb::LogicalType::HUGEINT)
             : value;
}

/**
  Convert a DuckDB value to a string for MariaDB string-like fields.
*/
static duckdb::string duckdb_value_as_string(const duckdb::Value &value)
{
  if (value.type().id() == duckdb::LogicalTypeId::BIT)
  {
    /* The first byte counts the unused bits of the next one, which are set */
    auto bits= duckdb::StringValue::Get(value).substr(1);
    if (!bits.empty())
      bits[0]&= 0xff >> duckdb::StringValue::Get(value)[0];
    return bits;
  }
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
      field->store(varchar, varchar_len,
                   field->has_charset() && value.type().id() ==
                                               duckdb::LogicalTypeId::VARCHAR
                       ? &my_charset_utf8mb4_general_ci
                       : &my_charset_bin);
      break;
    }
    case MYSQL_TYPE_VARCHAR:
    case MYSQL_TYPE_STRING:
    case MYSQL_TYPE_VAR_STRING: {
      if (value.type().id() == duckdb::LogicalTypeId::TIMESTAMP_TZ)
      {
        myduck::store_epoch_us(
            thd, field, value.GetValueUnsafe<duckdb::timestamp_tz_t>().value);
        break;
      }
      if (is_uuid_field(field) || is_inet_field(field))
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
        field->store(varchar, varchar_len, &my_charset_utf8mb4_general_ci);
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
    case MYSQL_TYPE_TINY:
    case MYSQL_TYPE_YEAR:
    case MYSQL_TYPE_SHORT:
    case MYSQL_TYPE_INT24:
    case MYSQL_TYPE_LONG: {
      int64_t v= whole_number(value).GetValue<int64_t>();
      if (v < 0 && field->is_unsigned())
        throw duckdb::OutOfRangeException(
            "BIGINT UNSIGNED value is out of range");
      field->store(v, field->is_unsigned());
      break;
    }
    case MYSQL_TYPE_LONGLONG: {
      int64_t v;
      if (field->is_unsigned())
      {
        v= whole_number(value).GetValue<uint64_t>();
      }
      else
      {
        v= whole_number(value).GetValue<int64_t>();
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
      /* store() would cut a long number off, and round it before it prints it */
      const double v= value.GetValue<double>();
      if (std::isfinite(v))
        float8store(field->ptr, v);
      else
        field->store(v);
      break;
    }
    case MYSQL_TYPE_DATE:
    case MYSQL_TYPE_NEWDATE: {
      if (value.type().id() == duckdb::LogicalTypeId::DATE)
      {
        myduck::store_date_days(
            thd, field, value.GetValueUnsafe<duckdb::date_t>().days);
        break;
      }
      if (value.type().id() == duckdb::LogicalTypeId::TIMESTAMP)
      {
        myduck::store_datetime_micros(
            thd, field, value.GetValueUnsafe<duckdb::timestamp_t>().value);
        break;
      }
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
      if (value.type().id() == duckdb::LogicalTypeId::TIMESTAMP)
      {
        myduck::store_datetime_micros(
            thd, field, value.GetValueUnsafe<duckdb::timestamp_t>().value);
        break;
      }
      if (value.type().id() == duckdb::LogicalTypeId::DATE)
      {
        myduck::store_date_days(
            thd, field, value.GetValueUnsafe<duckdb::date_t>().days);
        break;
      }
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

template <class T>
static T value_at(const duckdb::Vector &vector, size_t row)
{
  return duckdb::FlatVector::GetData<T>(vector)[row];
}

/** An integer of up to 64 bits, also as the digits of a DECIMAL */
static bool integer_at(const duckdb::Vector &vector, size_t row, int64_t &number)
{
  switch (vector.GetType().InternalType())
  {
  case duckdb::PhysicalType::INT8:
    number= value_at<int8_t>(vector, row);
    return true;
  case duckdb::PhysicalType::INT16:
    number= value_at<int16_t>(vector, row);
    return true;
  case duckdb::PhysicalType::INT32:
    number= value_at<int32_t>(vector, row);
    return true;
  case duckdb::PhysicalType::INT64:
    number= value_at<int64_t>(vector, row);
    return true;
  case duckdb::PhysicalType::UINT8:
    number= value_at<uint8_t>(vector, row);
    return true;
  case duckdb::PhysicalType::UINT16:
    number= value_at<uint16_t>(vector, row);
    return true;
  case duckdb::PhysicalType::UINT32:
    number= value_at<uint32_t>(vector, row);
    return true;
  default:
    return false;
  }
}

/** @return false for types that only a Value knows to convert */
static bool store_common_type(Field *field, const duckdb::Vector &vector,
                              size_t row, THD *thd)
{
  using duckdb::LogicalTypeId;
  const LogicalTypeId type= vector.GetType().id();
  switch (field->type())
  {
  case MYSQL_TYPE_TINY:
  case MYSQL_TYPE_SHORT:
  case MYSQL_TYPE_INT24:
  case MYSQL_TYPE_LONG:
  case MYSQL_TYPE_LONGLONG:
  {
    int64_t number;
    if (!vector.GetType().IsIntegral() || !integer_at(vector, row, number) ||
        (number < 0 && field->is_unsigned()))
      return false;
    field->store(number, field->is_unsigned());
    return true;
  }
  case MYSQL_TYPE_NEWDECIMAL:
  {
    int64_t number;
    if (type != LogicalTypeId::DECIMAL || !integer_at(vector, row, number))
      return false;
    char text[32], *start= text + sizeof(text);
    uint64_t digits= number < 0 ? -(uint64_t) number : (uint64_t) number;
    int scale= duckdb::DecimalType::GetScale(vector.GetType());
    for (int left= scale; digits || left >= 0; digits/= 10, left--)
    {
      if (left == 0 && scale)
        *--start= '.';
      *--start= (char) ('0' + digits % 10);
    }
    if (number < 0)
      *--start= '-';
    field->store(start, text + sizeof(text) - start, system_charset_info);
    return true;
  }
  case MYSQL_TYPE_DOUBLE:
  {
    if (type != LogicalTypeId::DOUBLE)
      return false;
    const double number= value_at<double>(vector, row);
    if (!std::isfinite(number))
      return false;
    float8store(field->ptr, number);
    return true;
  }
  case MYSQL_TYPE_VARCHAR:
  case MYSQL_TYPE_STRING:
  case MYSQL_TYPE_VAR_STRING:
  case MYSQL_TYPE_TINY_BLOB:
  case MYSQL_TYPE_MEDIUM_BLOB:
  case MYSQL_TYPE_LONG_BLOB:
  case MYSQL_TYPE_BLOB:
  {
    if (type != LogicalTypeId::VARCHAR || !field->has_charset() ||
        field->real_type() == MYSQL_TYPE_ENUM ||
        field->real_type() == MYSQL_TYPE_SET || is_uuid_field(field) ||
        is_inet_field(field))
      return false;
    const auto &text= duckdb::FlatVector::GetData<duckdb::string_t>(vector)[row];
    field->store(text.GetData(), text.GetSize(), &my_charset_utf8mb4_general_ci);
    return true;
  }
  case MYSQL_TYPE_DATE:
  case MYSQL_TYPE_NEWDATE:
  case MYSQL_TYPE_DATETIME:
  case MYSQL_TYPE_DATETIME2:
    if (type == LogicalTypeId::DATE)
      myduck::store_date_days(thd, field,
                              value_at<duckdb::date_t>(vector, row).days);
    else if (type == LogicalTypeId::TIMESTAMP)
      myduck::store_datetime_micros(
          thd, field, value_at<duckdb::timestamp_t>(vector, row).value);
    else
      return false;
    return true;
  case MYSQL_TYPE_TIMESTAMP:
  case MYSQL_TYPE_TIMESTAMP2:
    if (type != LogicalTypeId::TIMESTAMP_TZ)
      return false;
    myduck::store_epoch_us(
        thd, field, value_at<duckdb::timestamp_tz_t>(vector, row).value);
    return true;
  default:
    return false;
  }
}

void store_duckdb_vector_in_mysql_format(Field *field,
                                         const duckdb::Vector &vector,
                                         size_t row, THD *thd)
{
  if (vector.GetVectorType() == duckdb::VectorType::FLAT_VECTOR)
  {
    if (duckdb::FlatVector::IsNull(vector, row))
    {
      field->set_default();
      if (field->real_maybe_null())
        field->set_null();
      return;
    }
    field->set_notnull();
    if (store_common_type(field, vector, row, thd))
      return;
  }
  duckdb::Value value= vector.GetValue(row);
  store_duckdb_field_in_mysql_format(field, value, thd);
}
