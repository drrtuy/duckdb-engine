#include <my_global.h>
#include "m_string.h"

#undef UNKNOWN

#include "duckdb.hpp"
#include "duckdb_time_cast.h"
#include "duckdb/common/operator/cast_operators.hpp"
#include "duckdb/common/types/time.hpp"
#include "duckdb/function/cast/cast_function_set.hpp"
#include "duckdb/function/cast/vector_cast_helpers.hpp"

#include <cinttypes>

namespace myduck
{

duckdb::string_t duckdb_time_cast(duckdb::dtime_t time,
                                  duckdb::StringHeap &heap)
    asm("__real__ZN6duckdb10StringCast9OperationINS_12dtime_base_tILl1000000EEE"
        "EENS_8string_tET_RNS_10StringHeapE");
duckdb::string_t mariadb_time_cast(duckdb::dtime_t time,
                                   duckdb::StringHeap &heap)
    asm("__wrap__ZN6duckdb10StringCast9OperationINS_12dtime_base_tILl1000000EEE"
        "EENS_8string_tET_RNS_10StringHeapE");

std::string duckdb_time_to_string(duckdb::dtime_t time)
    asm("__real__ZN6duckdb4Time8ToStringB5cxx11ENS_12dtime_base_tILl1000000EEE");
std::string mariadb_time_to_string(duckdb::dtime_t time)
    asm("__wrap__ZN6duckdb4Time8ToStringB5cxx11ENS_12dtime_base_tILl1000000EEE");

static bool is_time_of_day(duckdb::dtime_t time)
{
  return time.value >= 0 && time.value <= duckdb::Interval::MICROS_PER_DAY;
}

static std::string long_time_to_text(duckdb::dtime_t time)
{
  const uint64_t us= time.value < 0 ? -static_cast<uint64_t>(time.value)
                                    : static_cast<uint64_t>(time.value);
  const uint64_t seconds= us / 1000000;
  char text[64];
  int length= snprintf(text, sizeof(text),
                       "%s%02" PRIu64 ":%02" PRIu64 ":%02" PRIu64 ".%06" PRIu64,
                       time.value < 0 ? "-" : "", seconds / 3600,
                       seconds / 60 % 60, seconds % 60, us % 1000000);
  if (us % 1000000 == 0)
    length-= 7;
  else
    while (text[length - 1] == '0')
      length--;
  return std::string(text, length);
}

duckdb::string_t mariadb_time_cast(duckdb::dtime_t time,
                                   duckdb::StringHeap &heap)
{
  return is_time_of_day(time) ? duckdb_time_cast(time, heap)
                              : heap.AddString(long_time_to_text(time));
}

std::string mariadb_time_to_string(duckdb::dtime_t time)
{
  return is_time_of_day(time) ? duckdb_time_to_string(time)
                              : long_time_to_text(time);
}

/*
  DuckDB turns an error of a function that is not marked as fallible into an
  internal error, and an internal error shuts the database down.
*/
[[noreturn]] void keep_function_error(const duckdb::Identifier &name,
                                      std::exception &error)
    asm("__wrap__ZN6duckdb29ThrowNonFallibleFunctionErrorERKNS_10IdentifierERSt"
        "9exception");

void keep_function_error(const duckdb::Identifier &, std::exception &)
{
  throw;
}

static bool parse_long_time(const char *text, size_t length,
                            duckdb::dtime_t &result)
{
  const char *position= text, *end= text + length;
  auto number= [&](size_t max_digits, int64_t &value) {
    const char *start= position;
    value= 0;
    while (position < end && size_t(position - start) < max_digits &&
           *position >= '0' && *position <= '9')
      value= value * 10 + (*position++ - '0');
    return size_t(position - start);
  };
  auto separator= [&](char c) {
    if (position == end || *position != c)
      return false;
    position++;
    return true;
  };

  const bool negative= separator('-');
  int64_t hours, minutes, seconds, fraction= 0;
  if (!number(3, hours) || !separator(':') || number(2, minutes) != 2 ||
      !separator(':') || number(2, seconds) != 2)
    return false;
  if (separator('.'))
  {
    size_t digits= number(6, fraction);
    if (!digits)
      return false;
    for (; digits < 6; digits++)
      fraction*= 10;
  }
  if (position != end || minutes > 59 || seconds > 59)
    return false;
  const int64_t us=
      ((hours * 60 + minutes) * 60 + seconds) * 1000000 + fraction;
  if (us > max_mariadb_time_us)
    return false;
  result= duckdb::dtime_t(negative ? -us : us);
  return true;
}

struct TextToTime
{
  template <class SOURCE, class RESULT>
  static bool Operation(SOURCE input, RESULT &result,
                        duckdb::CastParameters &parameters)
  {
    return parse_long_time(input.GetData(), input.GetSize(), result) ||
           duckdb::TryCastErrorMessage::Operation<SOURCE, RESULT>(
               input, result, parameters);
  }
};

static bool boolean_to_text(duckdb::Vector &source, duckdb::Vector &result,
                            duckdb::idx_t count, duckdb::CastParameters &)
{
  duckdb::UnaryExecutor::Execute<bool, duckdb::string_t>(
      source, result, count,
      [](bool value) { return duckdb::string_t(value ? "1" : "0", 1); });
  return true;
}

template <class T, my_gcvt_arg_type TYPE>
static bool number_to_text(duckdb::Vector &source, duckdb::Vector &result,
                           duckdb::idx_t count, duckdb::CastParameters &)
{
  duckdb::UnaryExecutor::Execute<T, duckdb::string_t>(
      source, result, count, [&](T value) {
        char text[FLOATING_POINT_BUFFER];
        const size_t length=
            my_gcvt(value, TYPE, sizeof(text) - 1, text, nullptr);
        return duckdb::StringVector::AddString(result, text, length);
      });
  return true;
}

void register_mariadb_casts(duckdb::DatabaseInstance &db)
{
  using duckdb::LogicalType;
  auto &casts= duckdb::CastFunctionSet::Get(db);
  casts.RegisterCastFunction(
      LogicalType::VARCHAR, LogicalType::TIME,
      duckdb::BoundCastInfo(
          &duckdb::VectorCastHelpers::TryCastErrorLoop<
              duckdb::string_t, duckdb::dtime_t, TextToTime>));
  /* true is 1 in MariaDB */
  casts.RegisterCastFunction(LogicalType::BOOLEAN, LogicalType::VARCHAR,
                             duckdb::BoundCastInfo(&boolean_to_text));
  /* 1 and 1e20, not 1.0 and 100000000000000000000.0 */
  casts.RegisterCastFunction(
      LogicalType::DOUBLE, LogicalType::VARCHAR,
      duckdb::BoundCastInfo(&number_to_text<double, MY_GCVT_ARG_DOUBLE>));
  casts.RegisterCastFunction(
      LogicalType::FLOAT, LogicalType::VARCHAR,
      duckdb::BoundCastInfo(&number_to_text<float, MY_GCVT_ARG_FLOAT>));
}

} // namespace myduck
