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
#include "../runtime/duckdb_time_cast.h"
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

/**
  Convert a DuckDB value to a string for MariaDB string-like fields.
*/
static duckdb::string duckdb_value_as_string(const duckdb::Value &value)
{
  if (value.type().InternalType() == duckdb::PhysicalType::VARCHAR)
    return value.GetValueUnsafe<duckdb::string>();
  if (value.type().id() == duckdb::LogicalTypeId::TIME)
    return myduck::long_time_to_text(value.GetValueUnsafe<duckdb::dtime_t>());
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
      if (is_uuid_field(field) ||
          !strncasecmp(field->type_handler()->name().ptr(), "inet", 4))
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

/**
  Whether a DATE, DATETIME, TIMESTAMP or TIME is in the range of the field
  that it was stored in. Storing one that is not leaves a zero or the largest
  value without saying so.
  @param field            the field that has the stored value
  @param value            the DuckDB value
*/
bool duckdb_time_is_in_range(Field *field, const duckdb::Value &value)
{
  if (value.IsNull())
    return true;

  constexpr long long micros_per_day= 86400LL * 1000000LL;
  constexpr long long first_day= -719162;
  constexpr long long last_day= 2932896;

  const duckdb::LogicalTypeId type_id= value.type().id();
  if (type_id == duckdb::LogicalTypeId::DATE)
  {
    const long long days= value.GetValueUnsafe<duckdb::date_t>().days;
    return (days >= first_day && days <= last_day) ||
           myduck::get_date_days(field) == days;
  }
  if (type_id == duckdb::LogicalTypeId::TIMESTAMP)
  {
    const long long micros=
        value.GetValueUnsafe<duckdb::timestamp_t>().value;
    if (micros >= first_day * micros_per_day &&
        micros < (last_day + 1) * micros_per_day)
      return true;
    const long long left= micros - myduck::get_datetime_micros(field);
    return left >= 0 && left < 1000000;
  }
  if (type_id == duckdb::LogicalTypeId::TIMESTAMP_TZ &&
      field->type() == MYSQL_TYPE_TIMESTAMP)
  {
    const long long micros=
        value.GetValueUnsafe<duckdb::timestamp_tz_t>().value;
    return (micros >= 1000000LL &&
            micros < ((long long) TIMESTAMP_MAX_VALUE + 1) * 1000000LL) ||
           myduck::get_timestamp_epoch_us(field) == micros;
  }
  if (type_id == duckdb::LogicalTypeId::TIME)
  {
    const long long micros= value.GetValueUnsafe<duckdb::dtime_t>().value;
    const long long limit=
        (long long) TIME_MAX_VALUE_SECONDS * 1000000LL + TIME_MAX_SECOND_PART;
    return micros >= -limit && micros <= limit;
  }
  return true;
}
