/*
  Copyright (c) 2026, MariaDB Foundation.
  Copyright (c) 2026, Roman Nozdrin <drrtuy@gmail.com>
  Copyright (c) 2026, Leonid Fedorov <leontodys@gmail.com>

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

#include <my_global.h>
#include "my_time.h"

#include "duckdb_mariadb_date.h"
#include "duckdb_mysql_compat.h"
#include "duckdb_unsuitable_text.h"
#include "mariadb_statement.h"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/exception/binder_exception.hpp"
#include "duckdb/common/types/date.hpp"
#include "duckdb/common/types/interval.hpp"
#include "duckdb/common/types/time.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/common/vector_operations/binary_executor.hpp"
#include "duckdb/common/vector_operations/unary_executor.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>

/* From base64.h, which is not in the packages for plugins */
extern "C" int my_base64_decode(const char *src, size_t src_len, void *dst,
                                const char **end_ptr, int flags);

namespace myduck
{

using duckdb::date_t;
using duckdb::interval_t;
using duckdb::LogicalType;
using duckdb::timestamp_t;

/* ----------------------------------------------------------------
   DATE_FORMAT()
   ---------------------------------------------------------------- */

static const char *const DAY_NAMES[]= {"Monday",   "Tuesday", "Wednesday",
                                       "Thursday", "Friday",  "Saturday",
                                       "Sunday"};
static const char *const MONTH_NAMES[]= {
    "January", "February", "March",     "April",   "May",      "June",
    "July",    "August",   "September", "October", "November", "December"};

struct DateFormatBindData : public duckdb::FunctionData
{
  explicit DateFormatBindData(std::string format_arg)
      : format(std::move(format_arg))
  {
  }
  duckdb::unique_ptr<duckdb::FunctionData> Copy() const override
  {
    return duckdb::make_uniq<DateFormatBindData>(format);
  }
  bool Equals(const duckdb::FunctionData &other) const override
  {
    return format == other.Cast<DateFormatBindData>().format;
  }

  const std::string format;
};

static duckdb::unique_ptr<duckdb::FunctionData>
bind_date_format(duckdb::BindScalarFunctionInput &input)
{
  const auto format= input.TryGetConstant(1);
  if (!format || format->IsNull())
    /* Also when the macro is created */
    return nullptr;
  return duckdb::make_uniq<DateFormatBindData>(format->ToString());
}

static const char *ordinal_suffix(int32_t day)
{
  if (day >= 10 && day <= 19)
    return "th";
  switch (day % 10)
  {
  case 1:
    return "st";
  case 2:
    return "nd";
  case 3:
    return "rd";
  default:
    return "th";
  }
}

static void append_number(std::string &out, int64_t number, int digits)
{
  char text[24];
  out.append(text, snprintf(text, sizeof(text), "%0*lld", digits,
                            (long long) number));
}

static std::string format_date(timestamp_t value, const std::string &format)
{
  date_t date;
  duckdb::dtime_t time;
  duckdb::Timestamp::Convert(value, date, time);
  int32_t year, month, day, hour, minute, second, micros;
  duckdb::Date::Convert(date, year, month, day);
  duckdb::Time::Convert(time, hour, minute, second, micros);
  const int32_t weekday= duckdb::Date::ExtractISODayOfTheWeek(date) - 1;
  const int32_t hour12= (hour + 11) % 12 + 1;
  const char *half= hour < 12 ? "AM" : "PM";

  std::string out;
  for (size_t i= 0; i < format.size(); i++)
  {
    if (format[i] != '%' || i + 1 == format.size())
    {
      out+= format[i];
      continue;
    }
    switch (format[++i])
    {
    case 'M':
      out+= MONTH_NAMES[month - 1];
      break;
    case 'b':
      out.append(MONTH_NAMES[month - 1], 3);
      break;
    case 'W':
      out+= DAY_NAMES[weekday];
      break;
    case 'a':
      out.append(DAY_NAMES[weekday], 3);
      break;
    case 'D':
      append_number(out, day, 1);
      out+= ordinal_suffix(day);
      break;
    case 'Y':
      append_number(out, year, 4);
      break;
    case 'y':
      append_number(out, year % 100, 2);
      break;
    case 'm':
      append_number(out, month, 2);
      break;
    case 'c':
      append_number(out, month, 1);
      break;
    case 'd':
      append_number(out, day, 2);
      break;
    case 'e':
      append_number(out, day, 1);
      break;
    case 'f':
      append_number(out, micros, 6);
      break;
    case 'H':
      append_number(out, hour, 2);
      break;
    case 'k':
      append_number(out, hour, 1);
      break;
    case 'h':
    case 'I':
      append_number(out, hour12, 2);
      break;
    case 'l':
      append_number(out, hour12, 1);
      break;
    case 'i':
      append_number(out, minute, 2);
      break;
    case 'S':
    case 's':
      append_number(out, second, 2);
      break;
    case 'p':
      out+= half;
      break;
    case 'r':
      append_number(out, hour12, 2);
      out+= ':';
      append_number(out, minute, 2);
      out+= ':';
      append_number(out, second, 2);
      out+= ' ';
      out+= half;
      break;
    case 'T':
      append_number(out, hour, 2);
      out+= ':';
      append_number(out, minute, 2);
      out+= ':';
      append_number(out, second, 2);
      break;
    case 'j':
      append_number(out, duckdb::Date::ExtractDayOfTheYear(date), 3);
      break;
    case 'w':
      append_number(out, (weekday + 1) % 7, 1);
      break;
    case 'U':
    case 'u':
    case 'V':
    case 'v':
    {
      uint32_t week_year;
      append_number(out,
                    mariadb_format_week((uint32_t) year, (uint32_t) month,
                                        (uint32_t) day, format[i], &week_year),
                    2);
      break;
    }
    case 'X':
    case 'x':
    {
      uint32_t week_year;
      mariadb_format_week((uint32_t) year, (uint32_t) month, (uint32_t) day,
                          format[i], &week_year);
      append_number(out, week_year, 4);
      break;
    }
    default:
      out+= format[i];
    }
  }
  return out;
}

static void date_format_func(duckdb::DataChunk &args,
                             duckdb::ExpressionState &state,
                             duckdb::Vector &result)
{
  const auto &bind_info=
      state.expr.Cast<duckdb::BoundFunctionExpression>().BindInfo();
  if (!bind_info)
    throw duckdb::InvalidInputException("DATE_FORMAT needs a constant format");
  const auto &format= bind_info->Cast<DateFormatBindData>().format;
  duckdb::UnaryExecutor::Execute<timestamp_t, duckdb::string_t>(
      args.data[0], result, args.size(),
      [&](timestamp_t value) -> duckdb::optional<duckdb::string_t> {
        if (!value.IsFinite() || format.empty())
          return duckdb::nullopt;
        return duckdb::StringVector::AddString(result,
                                               format_date(value, format));
      });
}

/* ----------------------------------------------------------------
   DATE plus or minus an interval
   ---------------------------------------------------------------- */

static bool has_only_days(const duckdb::Expression &interval)
{
  if (interval.GetExpressionClass() != duckdb::ExpressionClass::BOUND_FUNCTION)
    return false;
  const auto &name=
      interval.Cast<duckdb::BoundFunctionExpression>().Function().GetName();
  for (const char *days :
       {"to_days", "to_weeks", "to_months", "to_quarters", "to_years"})
    if (name == duckdb::Identifier(days))
      return true;
  return false;
}

template <class RESULT, bool SUBTRACT>
static void add_interval_func(duckdb::DataChunk &args,
                              duckdb::ExpressionState &,
                              duckdb::Vector &result)
{
  duckdb::BinaryExecutor::Execute<date_t, interval_t, RESULT>(
      args.data[0], args.data[1], result, args.size(),
      [](date_t date, interval_t interval) {
        if (SUBTRACT)
          interval= duckdb::Interval::Invert(interval);
        const timestamp_t sum= duckdb::Interval::Add(
            duckdb::Timestamp::FromDatetime(date, duckdb::dtime_t(0)),
            interval);
        if constexpr (std::is_same<RESULT, date_t>::value)
          return duckdb::Timestamp::GetDate(sum);
        else
          return sum;
      });
}

template <bool SUBTRACT>
static void resolve_add_interval(duckdb::ResolveScalarFunctionTypesInput &input)
{
  const auto constant= input.TryGetConstant(1);
  const bool only_days=
      constant ? !constant->IsNull() &&
                     constant->GetValue<interval_t>().micros == 0
               : has_only_days(input.GetArgument(1));
  if (!only_days)
    return;
  auto &function= input.GetBoundFunction();
  function.SetReturnType(LogicalType::DATE);
  function.SetFunctionCallback(add_interval_func<date_t, SUBTRACT>);
}

template <bool SUBTRACT>
static duckdb::ScalarFunctionSet add_interval(const char *name)
{
  duckdb::ScalarFunction function({LogicalType::DATE, LogicalType::INTERVAL},
                                  LogicalType::TIMESTAMP,
                                  add_interval_func<timestamp_t, SUBTRACT>);
  function.SetResolveTypesCallback(resolve_add_interval<SUBTRACT>);
  duckdb::ScalarFunctionSet set{duckdb::Identifier(name)};
  set.AddFunction(std::move(function));
  set.SetFallible();
  return set;
}

/* NULL for a date before the year 1 or after 9999 */
template <class T>
static void date_in_range_func(duckdb::DataChunk &args,
                               duckdb::ExpressionState &,
                               duckdb::Vector &result)
{
  static const int32_t first= duckdb::Date::FromDate(1, 1, 1).days,
                       last= duckdb::Date::FromDate(9999, 12, 31).days;
  duckdb::UnaryExecutor::Execute<T, T>(
      args.data[0], result, args.size(), [&](T value) -> duckdb::optional<T> {
        int64_t days;
        if constexpr (std::is_same_v<T, date_t>)
          days= value.days;
        else
          days= value.value / duckdb::Interval::MICROS_PER_DAY -
                (value.value % duckdb::Interval::MICROS_PER_DAY < 0);
        if (days < first || days > last)
          return duckdb::nullopt;
        return value;
      });
}

/* ----------------------------------------------------------------
   MARIADB_OTHER_TIME(text, type, compared)
   ---------------------------------------------------------------- */

static bool two_digits(const char *text, uint &value)
{
  if (!isdigit((uchar) text[0]) || !isdigit((uchar) text[1]))
    return false;
  value= (text[0] - '0') * 10 + text[1] - '0';
  return true;
}

/** '2024-01-31' or '2024-01-31 10:20:30' */
static bool is_plain_time(const char *text, size_t length, bool *has_time)
{
  uint century, year, month, day, hour= 0, minute= 0, second= 0;
  if ((length != 10 && length != 19) || text[4] != '-' || text[7] != '-' ||
      !two_digits(text, century) || !two_digits(text + 2, year) ||
      !two_digits(text + 5, month) || !two_digits(text + 8, day))
    return false;
  if (length == 19 &&
      (text[10] != ' ' || text[13] != ':' || text[16] != ':' ||
       !two_digits(text + 11, hour) || !two_digits(text + 14, minute) ||
       !two_digits(text + 17, second)))
    return false;
  year+= century * 100;
  *has_time= hour || minute || second;
  return year && hour < 24 && minute < 60 && second < 60 &&
         duckdb::Date::IsValid(year, month, day);
}

/**
  Whether DuckDB must not convert the text, because MariaDB has another value,
  one that DuckDB does not know, or a warning
  @param compared  a DATE is compared with the text as a DATETIME, and nothing
                   cuts the fraction of a second off
*/
static bool is_other_time(const duckdb::string_t &text, duckdb::LogicalTypeId type,
                          bool compared)
{
  bool has_time;
  if (is_plain_time(text.GetData(), text.GetSize(), &has_time) &&
      (type != duckdb::LogicalTypeId::TIME || text.GetSize() > 10))
    return type == duckdb::LogicalTypeId::DATE && compared && has_time;

  MYSQL_TIME time;
  MYSQL_TIME_STATUS status;
  my_time_status_init(&status);
  const duckdb::Value value(text.GetString());
  if (type == duckdb::LogicalTypeId::TIME)
  {
    if (str_to_datetime_or_date_or_time(text.GetData(), text.GetSize(), &time, 0,
                                        &status, TIME_MAX_HOUR, TIME_MAX_HOUR) ||
        status.warnings || time.neg || time.hour > 23 ||
        (time.time_type == MYSQL_TIMESTAMP_TIME ? time.day != 0
                                                : time.time_type !=
                                                      MYSQL_TIMESTAMP_DATETIME) ||
        (time.second_part && !compared))
      return true;
    const auto known= value.DefaultTryCastAs(LogicalType::TIME);
    return !known ||
           known->GetValueUnsafe<duckdb::dtime_t>().value !=
               (time.hour * 3600LL + time.minute * 60 + time.second) * 1000000 +
                   (longlong) time.second_part;
  }
  if (str_to_datetime_or_date(text.GetData(), text.GetSize(), &time, 0,
                              &status) ||
      status.warnings || !time.year || !time.month || !time.day)
    return true;
  const bool is_date= type == duckdb::LogicalTypeId::DATE;
  has_time= time.hour || time.minute || time.second || time.second_part;
  if (is_date ? compared && has_time : !compared && time.second_part)
    return true;
  const auto known=
      value.DefaultTryCastAs(is_date ? LogicalType::DATE : LogicalType::TIMESTAMP);
  date_t date;
  if (!known || !duckdb::Date::TryFromDate(time.year, time.month, time.day, date))
    return true;
  if (is_date)
    return known->GetValueUnsafe<date_t>() != date;
  return known->GetValueUnsafe<timestamp_t>() !=
         duckdb::Timestamp::FromDatetime(
             date, duckdb::dtime_t((time.hour * 3600LL + time.minute * 60 +
                                    time.second) *
                                       1000000 +
                                   (longlong) time.second_part));
}

/** What Blob::ToString() leaves as it is */
static void other_bytes_func(duckdb::DataChunk &args, duckdb::ExpressionState &,
                             duckdb::Vector &result)
{
  duckdb::UnaryExecutor::Execute<duckdb::string_t, bool>(
      args.data[0], result, args.size(), [](duckdb::string_t bytes) {
        return std::any_of(bytes.GetData(), bytes.GetData() + bytes.GetSize(),
                           [](uchar c) {
                             return c < 32 || c > 126 || strchr("\\'\"", c);
                           });
      });
}

/** NULL, as in MariaDB, for a text that is not base64 */
static void from_base64_func(duckdb::DataChunk &args, duckdb::ExpressionState &,
                             duckdb::Vector &result)
{
  std::string buffer;
  duckdb::UnaryExecutor::Execute<duckdb::string_t, duckdb::string_t>(
      args.data[0], result, args.size(),
      [&](duckdb::string_t text) -> duckdb::optional<duckdb::string_t> {
        buffer.resize(text.GetSize() + 3);
        const char *end= nullptr;
        const int length= my_base64_decode(text.GetData(), text.GetSize(),
                                           buffer.data(), &end, 0);
        if (length < 0 || end < text.GetData() + text.GetSize())
          return duckdb::nullopt;
        return duckdb::StringVector::AddStringOrBlob(result, buffer.data(),
                                                     length);
      });
}

static void cut_func(duckdb::DataChunk &args, duckdb::ExpressionState &,
                     duckdb::Vector &result)
{
  const size_t most= args.data[1].GetValue(0).GetValue<uint64_t>();
  duckdb::UnaryExecutor::Execute<duckdb::string_t, duckdb::string_t>(
      args.data[0], result, args.size(), [&](duckdb::string_t text) {
        if (text.GetSize() <= most)
          return duckdb::StringVector::AddString(result, text);
        size_t length= most;
        while (length && ((uchar) text.GetData()[length] & 0xC0) == 0x80)
          length--;
        return duckdb::StringVector::AddString(result, text.GetData(), length);
      });
}

static void other_time_func(duckdb::DataChunk &args, duckdb::ExpressionState &,
                            duckdb::Vector &result)
{
  const auto type= duckdb::TransformStringToLogicalTypeId(
      args.data[1].GetValue(0).ToString());
  const bool compared= args.data[2].GetValue(0).GetValue<bool>();
  duckdb::UnaryExecutor::Execute<duckdb::string_t, bool>(
      args.data[0], result, args.size(), [&](duckdb::string_t text) {
        return is_other_time(text, type, compared);
      });
}

/* ----------------------------------------------------------------
   Registration
   ---------------------------------------------------------------- */

void register_mariadb_date_functions(duckdb::DatabaseInstance &db)
{
  auto &catalog= duckdb::Catalog::GetSystemCatalog(db);
  auto transaction= duckdb::CatalogTransaction::GetSystemTransaction(db);
  auto add= [&](duckdb::ScalarFunctionSet set) {
    duckdb::CreateScalarFunctionInfo info(std::move(set));
    info.on_conflict= duckdb::OnCreateConflict::ALTER_ON_CONFLICT;
    catalog.CreateFunction(transaction, info);
  };
  duckdb::ScalarFunctionSet in_range(MARIADB_DATE_IN_RANGE);
  in_range.AddFunction(duckdb::ScalarFunction(
      {LogicalType::DATE}, LogicalType::DATE, date_in_range_func<date_t>));
  in_range.AddFunction(duckdb::ScalarFunction({LogicalType::TIMESTAMP},
                                              LogicalType::TIMESTAMP,
                                              date_in_range_func<timestamp_t>));
  in_range.AddFunction(
      duckdb::ScalarFunction({LogicalType::TIMESTAMP_TZ},
                             LogicalType::TIMESTAMP_TZ,
                             date_in_range_func<duckdb::timestamp_tz_t>));
  add(std::move(in_range));
  duckdb::ScalarFunctionSet format("mariadb_date_format");
  format.AddFunction(duckdb::ScalarFunction(
      {LogicalType::TIMESTAMP, LogicalType::VARCHAR}, LogicalType::VARCHAR,
      date_format_func, bind_date_format));
  add(std::move(format));
  duckdb::ScalarFunctionSet other_time(MARIADB_OTHER_TIME);
  other_time.AddFunction(duckdb::ScalarFunction(
      {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::BOOLEAN},
      LogicalType::BOOLEAN, other_time_func));
  add(std::move(other_time));
  for (const auto &[name, function] :
       {std::pair(MARIADB_OTHER_BYTES,
                  duckdb::ScalarFunction({LogicalType::BLOB},
                                         LogicalType::BOOLEAN,
                                         other_bytes_func)),
        std::pair(MARIADB_FROM_BASE64,
                  duckdb::ScalarFunction({LogicalType::VARCHAR},
                                         LogicalType::BLOB, from_base64_func)),
        std::pair(MARIADB_CUT, duckdb::ScalarFunction(
                                   {LogicalType::VARCHAR, LogicalType::UBIGINT},
                                   LogicalType::VARCHAR, cut_func))})
  {
    duckdb::ScalarFunctionSet set{duckdb::Identifier(name)};
    set.AddFunction(function);
    add(std::move(set));
  }
  add(add_interval<false>("+"));
  add(add_interval<true>("-"));
}

} // namespace myduck
