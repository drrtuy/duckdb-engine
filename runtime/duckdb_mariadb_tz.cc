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
#include <mysql_version.h>
#include "my_time.h" /* TIMESTAMP_MAX_VALUE */
#include "m_string.h"
#include "m_ctype.h"

#include "duckdb_mariadb_tz.h"
#include "duckdb_plan_bounds.h"
#include "duckdb_unsuitable_text.h"
#include "mariadb_checks.h"
#include "duckdb_mariadb_collation.h"
#include "duckdb_mariadb_date.h"
#include "duckdb_mariadb_enum.h"
#include "duckdb_mariadb_integer.h"
#include "duckdb_mariadb_round.h"
#include "duckdb_timezone.h"
#include "mariadb_dialect.h"
#include "mariadb_statement.h"

#include "duckdb/planner/operator/logical_window.hpp"
#include "duckdb/function/window_function.hpp"
#include "duckdb/function/cast/cast_statistics.hpp"
#include "duckdb/function/builtin_function_lookup.hpp"
#include "duckdb/parser/constraints/unique_constraint.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/aggregate_function_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/duck_table_entry.hpp"
#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/operator/cast_operators.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/common/vector_operations/ternary_executor.hpp"
#include "duckdb/common/vector_operations/binary_executor.hpp"
#include "duckdb/common/vector_operations/unary_executor.hpp"
#include "duckdb/function/function_binder.hpp"
#include "duckdb/function/scalar/regexp.hpp"
#include "duckdb/function/aggregate/distributive_function_utils.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/client_config.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/optimizer/optimizer_extension.hpp"
#include "duckdb/execution/index/bound_index.hpp"
#include "duckdb/execution/index/unbound_index.hpp"
#include "duckdb/storage/data_table.hpp"
#include "duckdb/storage/statistics/string_stats.hpp"
#include "duckdb/storage/index.hpp"
#include "duckdb/storage/table/index_entry.hpp"
#include "duckdb/storage/table/data_table_info.hpp"
#include "duckdb/storage/table/table_index_list.hpp"
#include "duckdb/function/cast/cast_function_set.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/planner/expression/bound_between_expression.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/expression/bound_case_expression.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/operator/logical_delim_get.hpp"
#include "duckdb/planner/operator/logical_set_operation.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/planner/operator/logical_cte.hpp"
#include "duckdb/planner/operator/logical_cteref.hpp"
#include "duckdb/planner/operator/logical_distinct.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_cross_product.hpp"
#include "duckdb/planner/operator/logical_column_data_get.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_window_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "timezone.hpp" /* DuckDB ICU extension: datetime::TimeZone */

#include <algorithm>
#include <set>
#include <cmath>
#include <limits>
#include <optional>
#include <string_view>
#include <unordered_map>

namespace myduck
{

using duckdb::LogicalType;
using duckdb::datetime::LocalOption;
using duckdb::datetime::TimeZone;

/* ----------------------------------------------------------------
   Zones and local time
   ---------------------------------------------------------------- */

/* A zone by ICU id, matched case-insensitively like SET TimeZone */
static duckdb::unique_ptr<TimeZone> find_zone(const std::string &id)
{
  if (id.empty())
    return nullptr;
  if (auto zone= TimeZone::TryCreate(id))
    return zone;
  for (const auto &candidate : TimeZone::GetAvailableIds())
    if (duckdb::StringUtil::CIEquals(candidate, id))
      return TimeZone::TryCreate(candidate);
  return nullptr;
}

static int32_t zone_offset_ms(const TimeZone &zone, int64_t utc_ms)
{
  int32_t raw, dst;
  zone.GetOffset(utc_ms, raw, dst);
  return raw + dst;
}

/* The instants a local time stands for in a zone, in epoch µs */
struct LocalTimeInstants
{
  enum Kind
  {
    SINGLE,   /* i1 */
    REPEATED, /* i1 < i2; the second occurrence starts at t */
    SKIPPED   /* no instant; the clocks jump at t */
  } kind;
  int64_t i1= 0, i2= 0, t= 0;
  /* SKIPPED: the instant MariaDB stores, t plus the fraction of a second */
  int64_t skipped_us= 0;
};

/* First millisecond in (lo, hi] whose offset differs from lo's */
static int64_t find_transition_ms(const TimeZone &zone, int64_t lo,
                                  int64_t hi)
{
  int32_t before= zone_offset_ms(zone, lo);
  while (lo < hi)
  {
    int64_t mid= lo + (hi - lo) / 2;
    if (zone_offset_ms(zone, mid) == before)
      lo= mid + 1;
    else
      hi= mid;
  }
  return lo;
}

static LocalTimeInstants local_time_instants(const TimeZone &zone,
                                             int64_t local_us)
{
  int64_t local_ms= local_us / 1000, rem_us= local_us % 1000;
  if (rem_us < 0)
  {
    local_ms--;
    rem_us+= 1000;
  }
  int64_t frac_us= local_us % 1000000; /* MariaDB keeps second_part */
  if (frac_us < 0)
    frac_us+= 1000000;
  int32_t raw, dst;
  zone.GetOffsetFromLocal(local_ms, LocalOption::FORMER, LocalOption::FORMER,
                          raw, dst);
  int64_t a= local_ms - (raw + dst);
  zone.GetOffsetFromLocal(local_ms, LocalOption::LATTER, LocalOption::LATTER,
                          raw, dst);
  int64_t b= local_ms - (raw + dst);
  bool a_ok= a + zone_offset_ms(zone, a) == local_ms;
  bool b_ok= b + zone_offset_ms(zone, b) == local_ms;
  int64_t lo= std::min(a, b), hi= std::max(a, b);

  LocalTimeInstants r;
  if (a_ok && b_ok && a != b)
  {
    r.kind= LocalTimeInstants::REPEATED;
    r.i1= lo * 1000 + rem_us;
    r.i2= hi * 1000 + rem_us;
    r.t= find_transition_ms(zone, lo, hi) * 1000;
  }
  else if (a_ok || b_ok)
  {
    r.kind= LocalTimeInstants::SINGLE;
    r.i1= (a_ok ? a : b) * 1000 + rem_us;
  }
  else
  {
    r.kind= LocalTimeInstants::SKIPPED;
    r.t= find_transition_ms(zone, lo, hi) * 1000;
    r.skipped_us= r.t + frac_us;
  }
  return r;
}

/* Local times this far from the timestamp range limits are rejected
   rather than shifted by a zone offset, which could overflow */
static const int64_t LOCAL_RANGE_MARGIN_US= 2LL * 86400 * 1000000;

static bool local_in_range(duckdb::timestamp_t local)
{
  return local.value > std::numeric_limits<int64_t>::min() +
                           LOCAL_RANGE_MARGIN_US &&
         local.value < std::numeric_limits<int64_t>::max() -
                           LOCAL_RANGE_MARGIN_US;
}

/*
  Instant (epoch µs) of a naive local time, resolved the MariaDB way: a
  time a DST change skips maps to the transition instant (keeping the
  fraction of a second), one that occurs twice to the earlier instant,
  or to the later one when repeated_later is set (time_zone=SYSTEM,
  which goes through libc). Infinities pass through. The caller checks
  local_in_range().
*/
static int64_t local_to_epoch_us(const TimeZone &zone, bool repeated_later,
                                 duckdb::timestamp_t local)
{
  if (!local.IsFinite())
    return local.value;
  auto in= local_time_instants(zone, local.value);
  switch (in.kind)
  {
  case LocalTimeInstants::REPEATED:
    return repeated_later ? in.i2 : in.i1;
  case LocalTimeInstants::SKIPPED:
    return in.skipped_us;
  default:
    return in.i1;
  }
}

/* Naive local timestamp of an instant (epoch µs) */
static duckdb::timestamp_t epoch_to_local(const TimeZone &zone,
                                          int64_t epoch_us)
{
  if (!duckdb::timestamp_t(epoch_us).IsFinite())
    return duckdb::timestamp_t(epoch_us);
  int64_t epoch_ms= epoch_us / 1000;
  if (epoch_us % 1000 < 0)
    epoch_ms--;
  return duckdb::timestamp_t(epoch_us +
                             (int64_t) zone_offset_ms(zone, epoch_ms) * 1000);
}

/* ----------------------------------------------------------------
   Session time zone, bound per statement
   ---------------------------------------------------------------- */

static bool get_user_variable(duckdb::ClientContext &context,
                              const char *name, duckdb::Value &value)
{
  return duckdb::ClientConfig::GetConfig(context).GetUserVariable(
             std::string(name), value) &&
         !value.IsNull();
}

/* A boolean user variable; anything but a true BOOLEAN reads as false */
static bool get_bool_variable(duckdb::ClientContext &context,
                              const char *name)
{
  duckdb::Value value;
  return get_user_variable(context, name, value) &&
         value.type().id() == duckdb::LogicalTypeId::BOOLEAN &&
         duckdb::BooleanValue::Get(value);
}

struct SessionZoneBindData : public duckdb::FunctionData
{
  std::string zone_name;   /* DuckDB TimeZone setting */
  bool repeated_later;     /* MARIADB_TZ_REPEATED_LATER_VAR */
  std::string system_zone; /* MARIADB_SYSTEM_TZ_VAR */
  duckdb::unique_ptr<TimeZone> zone;

  SessionZoneBindData(std::string name, bool later, std::string system)
      : zone_name(std::move(name)), repeated_later(later),
        system_zone(std::move(system)), zone(find_zone(zone_name))
  {
    if (!zone)
      zone= TimeZone::TryCreate("UTC");
  }
  duckdb::unique_ptr<duckdb::FunctionData> Copy() const override
  {
    return duckdb::make_uniq<SessionZoneBindData>(zone_name, repeated_later,
                                                  system_zone);
  }
  bool Equals(const duckdb::FunctionData &other) const override
  {
    auto &o= other.Cast<SessionZoneBindData>();
    return zone_name == o.zone_name && repeated_later == o.repeated_later &&
           system_zone == o.system_zone;
  }
};

static duckdb::unique_ptr<duckdb::FunctionData>
session_zone_bind(duckdb::BindScalarFunctionInput &input)
{
  auto &context= input.GetClientContext();
  duckdb::Value value;
  std::string zone= "UTC";
  if (context.TryGetCurrentSetting("TimeZone", value) && !value.IsNull())
    zone= value.ToString();
  bool later= get_bool_variable(context, MARIADB_TZ_REPEATED_LATER_VAR);
  std::string system_zone;
  if (get_user_variable(context, MARIADB_SYSTEM_TZ_VAR, value))
    system_zone= value.ToString();
  return duckdb::make_uniq<SessionZoneBindData>(zone, later, system_zone);
}

static const SessionZoneBindData &bind_data(duckdb::ExpressionState &state)
{
  return state.expr.Cast<duckdb::BoundFunctionExpression>()
      .BindInfo()
      ->Cast<SessionZoneBindData>();
}

static void register_function(duckdb::DatabaseInstance &db,
                              duckdb::ScalarFunctionSet set)
{
  auto &catalog= duckdb::Catalog::GetSystemCatalog(db);
  auto transaction= duckdb::CatalogTransaction::GetSystemTransaction(db);
  duckdb::CreateScalarFunctionInfo info(std::move(set));
  info.on_conflict= duckdb::OnCreateConflict::ALTER_ON_CONFLICT;
  catalog.CreateFunction(transaction, info);
}

/* ----------------------------------------------------------------
   MARIADB_UNIX_TIMESTAMP(TIMESTAMP | TIMESTAMPTZ) -> BIGINT
   Epoch seconds as MariaDB's UNIX_TIMESTAMP() computes them: a naive
   TIMESTAMP is local time in the session zone, fractions are truncated,
   and the result is NULL outside MariaDB's TIMESTAMP range (at or
   before the epoch, after TIMESTAMP_MAX_VALUE). The zero TIMESTAMP
   gives 0, as for a MariaDB TIMESTAMP column.
   ---------------------------------------------------------------- */

static duckdb::optional<int64_t> epoch_us_to_unix_timestamp(int64_t us)
{
  if (us <= 0 || us / 1000000 > (int64_t) TIMESTAMP_MAX_VALUE)
    return {};
  return us / 1000000;
}

static void unix_timestamp_tz_func(duckdb::DataChunk &args,
                                   duckdb::ExpressionState &,
                                   duckdb::Vector &result)
{
  duckdb::UnaryExecutor::Execute<duckdb::timestamp_tz_t, int64_t>(
      args.data[0], result, args.size(),
      [](duckdb::timestamp_tz_t ts) -> duckdb::optional<int64_t> {
        if (ts.value == zero_timestamp_epoch_us)
          return 0;
        return epoch_us_to_unix_timestamp(ts.value);
      });
}

static void unix_timestamp_local_func(duckdb::DataChunk &args,
                                      duckdb::ExpressionState &state,
                                      duckdb::Vector &result)
{
  auto &info= bind_data(state);
  duckdb::UnaryExecutor::Execute<duckdb::timestamp_t, int64_t>(
      args.data[0], result, args.size(),
      [&](duckdb::timestamp_t ts) -> duckdb::optional<int64_t> {
        if (!ts.IsFinite() || !local_in_range(ts))
          return {};
        return epoch_us_to_unix_timestamp(
            local_to_epoch_us(*info.zone, info.repeated_later, ts));
      });
}

static void from_unixtime_func(duckdb::DataChunk &args,
                               duckdb::ExpressionState &state,
                               duckdb::Vector &result)
{
  /* MariaDB 11.4 has a time for 0 */
  constexpr int64_t FIRST= MYSQL_VERSION_ID < 110500 ? 0 : 1;
  const auto &zone= *bind_data(state).zone;
  duckdb::UnaryExecutor::Execute<int64_t, duckdb::timestamp_t>(
      args.data[0], result, args.size(),
      [&](int64_t seconds) -> duckdb::optional<duckdb::timestamp_t> {
        if (seconds < FIRST || seconds > (int64_t) TIMESTAMP_MAX_VALUE)
          return {};
        return epoch_to_local(zone, seconds * 1000000);
      });
}

static const char *const TO_TIMESTAMPTZ= "mariadb_to_timestamptz";
static const char *const TRY_TO_TIMESTAMPTZ= "mariadb_try_to_timestamptz";

/* ----------------------------------------------------------------
   MARIADB_TO_TIMESTAMPTZ(TIMESTAMP | DATE | VARCHAR) -> TIMESTAMPTZ
   The cast to TIMESTAMPTZ with MariaDB's local time rules. VARCHAR is
   parsed like DuckDB's cast: an explicit offset is honored, a zone name
   in the string is used instead of the session zone. The try_ variant
   gives NULL where the cast would fail.
   ---------------------------------------------------------------- */

/* A local time as TIMESTAMPTZ; NULL (TRY) or an error when out of range */
template <bool TRY>
static duckdb::optional<duckdb::timestamp_tz_t>
local_to_timestamptz(const SessionZoneBindData &info, duckdb::timestamp_t ts)
{
  if (!local_in_range(ts))
  {
    if (TRY)
      return {};
    throw duckdb::ConversionException("Timestamp out of range: %s",
                                      duckdb::Timestamp::ToString(ts));
  }
  return duckdb::timestamp_tz_t(
      local_to_epoch_us(*info.zone, info.repeated_later, ts));
}

template <bool TRY>
static void to_timestamptz_local_func(duckdb::DataChunk &args,
                                      duckdb::ExpressionState &state,
                                      duckdb::Vector &result)
{
  auto &info= bind_data(state);
  duckdb::UnaryExecutor::Execute<duckdb::timestamp_t, duckdb::timestamp_tz_t>(
      args.data[0], result, args.size(), [&](duckdb::timestamp_t ts) {
        return local_to_timestamptz<TRY>(info, ts);
      });
}

template <bool TRY>
static void to_timestamptz_date_func(duckdb::DataChunk &args,
                                     duckdb::ExpressionState &state,
                                     duckdb::Vector &result)
{
  auto &info= bind_data(state);
  duckdb::UnaryExecutor::Execute<duckdb::date_t, duckdb::timestamp_tz_t>(
      args.data[0], result, args.size(),
      [&](duckdb::date_t date) -> duckdb::optional<duckdb::timestamp_tz_t> {
        duckdb::timestamp_t ts;
        if (!duckdb::TryCast::Operation(date, ts, false))
        {
          if (TRY)
            return {};
          throw duckdb::ConversionException("Date out of range: %s",
                                            duckdb::Date::ToString(date));
        }
        return local_to_timestamptz<TRY>(info, ts);
      });
}

template <bool TRY>
static void to_timestamptz_varchar_func(duckdb::DataChunk &args,
                                        duckdb::ExpressionState &state,
                                        duckdb::Vector &result)
{
  auto &info= bind_data(state);
  std::unordered_map<std::string, duckdb::unique_ptr<TimeZone>> named;
  duckdb::UnaryExecutor::Execute<duckdb::string_t, duckdb::timestamp_tz_t>(
      args.data[0], result, args.size(),
      [&](duckdb::string_t input) -> duckdb::optional<duckdb::timestamp_tz_t> {
        duckdb::timestamp_t ts;
        duckdb::string_t tz(nullptr, 0);
        bool has_offset= false;
        auto status= duckdb::Timestamp::TryConvertTimestampTZ(
            input.GetData(), input.GetSize(), ts, true, has_offset, tz);
        if (status != duckdb::TimestampCastResult::SUCCESS)
        {
          if (TRY)
            return {};
          throw duckdb::ConversionException(
              status == duckdb::TimestampCastResult::ERROR_RANGE
                  ? duckdb::Timestamp::RangeError(input)
                  : duckdb::Timestamp::FormatError(input));
        }
        if (has_offset)
          return duckdb::timestamp_tz_t(ts);
        const TimeZone *zone= info.zone.get();
        if (tz.GetSize())
        {
          std::string name= tz.GetString();
          auto it= named.find(name);
          if (it == named.end())
            it= named.emplace(name, find_zone(name)).first;
          if (!it->second)
          {
            if (TRY)
              return {};
            throw duckdb::ConversionException("Unknown TimeZone '%s'", name);
          }
          zone= it->second.get();
        }
        if (!local_in_range(ts))
        {
          if (TRY)
            return {};
          throw duckdb::ConversionException(
              duckdb::Timestamp::RangeError(input));
        }
        return duckdb::timestamp_tz_t(
            local_to_epoch_us(*zone, info.repeated_later, ts));
      });
}

static duckdb::ScalarFunctionSet to_timestamptz_functions(bool try_cast)
{
  duckdb::ScalarFunctionSet set(try_cast ? TRY_TO_TIMESTAMPTZ
                                         : TO_TIMESTAMPTZ);
  set.AddFunction(duckdb::ScalarFunction(
      {LogicalType::TIMESTAMP}, LogicalType::TIMESTAMP_TZ,
      try_cast ? to_timestamptz_local_func<true>
               : to_timestamptz_local_func<false>,
      session_zone_bind));
  set.AddFunction(duckdb::ScalarFunction(
      {LogicalType::DATE}, LogicalType::TIMESTAMP_TZ,
      try_cast ? to_timestamptz_date_func<true>
               : to_timestamptz_date_func<false>,
      session_zone_bind));
  set.AddFunction(duckdb::ScalarFunction(
      {LogicalType::VARCHAR}, LogicalType::TIMESTAMP_TZ,
      try_cast ? to_timestamptz_varchar_func<true>
               : to_timestamptz_varchar_func<false>,
      session_zone_bind));
  if (!try_cast)
    set.SetFallible();
  return set;
}

/* ----------------------------------------------------------------
   MARIADB_CONVERT_TZ(TIMESTAMP | TIMESTAMPTZ, VARCHAR, VARCHAR)
     -> TIMESTAMP
   MariaDB's CONVERT_TZ(): zones are MariaDB names (SYSTEM, "+05:30",
   names in the time zone tables); an unknown zone gives NULL; a value
   outside the TIMESTAMP range is returned unchanged. A TIMESTAMPTZ
   argument (a TIMESTAMP column) is first read in the session zone.
   ---------------------------------------------------------------- */

struct ResolvedZone
{
  duckdb::unique_ptr<TimeZone> zone;
  bool repeated_later= false;
};

static const ResolvedZone &
resolve_mariadb_zone(const SessionZoneBindData &info,
                     std::unordered_map<std::string, ResolvedZone> &cache,
                     const std::string &name)
{
  auto it= cache.find(name);
  if (it != cache.end())
    return it->second;
  ResolvedZone resolved;
  if (duckdb::StringUtil::CIEquals(name, "SYSTEM"))
  {
    resolved.zone= find_zone(info.system_zone);
    resolved.repeated_later= true;
  }
  else
    resolved.zone= find_zone(mariadb_zone_name_to_icu(name));
  return cache.emplace(name, std::move(resolved)).first->second;
}

static duckdb::optional<duckdb::timestamp_t>
convert_tz(const SessionZoneBindData &info,
           std::unordered_map<std::string, ResolvedZone> &cache,
           duckdb::timestamp_t local, duckdb::string_t from,
           duckdb::string_t to)
{
  auto &from_zone= resolve_mariadb_zone(info, cache, from.GetString());
  auto &to_zone= resolve_mariadb_zone(info, cache, to.GetString());
  if (!from_zone.zone || !to_zone.zone)
    return {};
  if (!local.IsFinite() || !local_in_range(local))
    return {};
  int64_t epoch_us=
      local_to_epoch_us(*from_zone.zone, from_zone.repeated_later, local);
  int64_t sec= epoch_us / 1000000;
  if (epoch_us % 1000000 < 0)
    sec--;
  if (sec < 1 || sec > (int64_t) TIMESTAMP_MAX_VALUE)
    return local;
  return epoch_to_local(*to_zone.zone, epoch_us);
}

static void convert_tz_local_func(duckdb::DataChunk &args,
                                  duckdb::ExpressionState &state,
                                  duckdb::Vector &result)
{
  auto &info= bind_data(state);
  std::unordered_map<std::string, ResolvedZone> cache;
  duckdb::TernaryExecutor::Execute<duckdb::timestamp_t, duckdb::string_t,
                                   duckdb::string_t, duckdb::timestamp_t>(
      args.data[0], args.data[1], args.data[2], result,
      [&](duckdb::timestamp_t ts, duckdb::string_t from, duckdb::string_t to)
          -> duckdb::optional<duckdb::timestamp_t> {
        return convert_tz(info, cache, ts, from, to);
      });
}

static void local_time_func(duckdb::DataChunk &args,
                            duckdb::ExpressionState &state,
                            duckdb::Vector &result)
{
  auto &info= bind_data(state);
  duckdb::UnaryExecutor::Execute<duckdb::timestamp_tz_t, duckdb::timestamp_t>(
      args.data[0], result, args.size(), [&](duckdb::timestamp_tz_t ts) {
        return epoch_to_local(*info.zone, ts.value);
      });
}

static void convert_tz_instant_func(duckdb::DataChunk &args,
                                    duckdb::ExpressionState &state,
                                    duckdb::Vector &result)
{
  auto &info= bind_data(state);
  std::unordered_map<std::string, ResolvedZone> cache;
  duckdb::TernaryExecutor::Execute<duckdb::timestamp_tz_t, duckdb::string_t,
                                   duckdb::string_t, duckdb::timestamp_t>(
      args.data[0], args.data[1], args.data[2], result,
      [&](duckdb::timestamp_tz_t ts, duckdb::string_t from,
          duckdb::string_t to) -> duckdb::optional<duckdb::timestamp_t> {
        if (ts.value == zero_timestamp_epoch_us)
          return {};
        return convert_tz(info, cache, epoch_to_local(*info.zone, ts.value),
                          from, to);
      });
}

/* ----------------------------------------------------------------
   Optimizer extension: casts to TIMESTAMPTZ with MariaDB rules
   ---------------------------------------------------------------- */

/** @param is_number  set to false if MariaDB would warn of the text */
static double text_to_double(duckdb::string_t text, bool *is_number= nullptr)
{
  const char *begin= text.GetData();
  const char *end= begin + text.GetSize();
  while (begin < end && my_isspace(&my_charset_latin1, *begin))
    begin++;
  char *stop= const_cast<char *>(end);
  int error;
  const double number= my_strtod(begin, &stop, &error);
  if (is_number)
    *is_number&= !error && stop != begin &&
                 std::all_of(static_cast<const char *>(stop), end,
                             [](char c) { return c == ' '; });
  return number;
}

bool is_number_text(const std::string &text)
{
  bool is_number= true;
  text_to_double(duckdb::string_t(text), &is_number);
  return is_number;
}

bool is_compared_as_double(duckdb::ClientContext &context,
                           const duckdb::Expression &operand, double *number)
{
  if (operand.GetExpressionClass() !=
          duckdb::ExpressionClass::BOUND_FUNCTION ||
      !duckdb::BoundCastExpression::IsCast(operand))
    return false;
  const auto &cast= operand.Cast<duckdb::BoundFunctionExpression>();
  const auto &type= duckdb::BoundCastExpression::TargetType(cast);
  const auto &child= duckdb::BoundCastExpression::Child(cast);
  duckdb::Value text;
  if (!type.IsNumeric() ||
      duckdb::BoundCastExpression::SourceType(cast).id() !=
          duckdb::LogicalTypeId::VARCHAR ||
      !child.IsFoldable() ||
      !duckdb::ExpressionExecutor::TryEvaluateScalar(context, child, text) ||
      text.IsNull())
    return false;
  const std::string string= text.ToString();
  *number= text_to_double(duckdb::string_t(string));
  /* A DOUBLE does not tell larger integers apart */
  if (std::fabs(*number) >= 1e15)
    return false;
  const auto value= text.TryCastAs(context, type);
  if (!value)
    return true;
  const auto converted= value->TryCastAs(context, LogicalType::DOUBLE);
  return !converted || converted->GetValue<double>() != *number;
}

static const char *const TEXT_TO_DOUBLE= "mariadb_text_to_double";

/* The number that the text starts with, else 0 */
static void text_to_double_func(duckdb::DataChunk &args,
                                duckdb::ExpressionState &state,
                                duckdb::Vector &result)
{
  bool are_numbers= true;
  duckdb::UnaryExecutor::Execute<duckdb::string_t, double>(
      args.data[0], result, args.size(), [&](duckdb::string_t text) {
        return text_to_double(text, &are_numbers);
      });
  if (!are_numbers)
    note_warning(state.GetContext());
}

static const char *const WITHOUT_TRAILING_SPACES=
    "mariadb_without_trailing_spaces";

static duckdb::string_t without_trailing_spaces(duckdb::string_t text)
{
  const char *data= text.GetData();
  uint32_t length= (uint32_t) text.GetSize();
  if (!length || data[length - 1] != ' ')
    return text;
  while (length && data[length - 1] == ' ')
    length--;
  return duckdb::string_t(data, length);
}

static const char *const IS_PADDED_KEY= "mariadb_is_padded_key";

static void is_padded_key_func(duckdb::DataChunk &args,
                               duckdb::ExpressionState &,
                               duckdb::Vector &result)
{
  duckdb::BinaryExecutor::Execute<duckdb::string_t, duckdb::string_t, bool>(
      args.data[0], args.data[1], result, args.size(),
      [](duckdb::string_t text, duckdb::string_t key) {
        return without_trailing_spaces(text) == key;
      });
}

static void without_trailing_spaces_func(duckdb::DataChunk &args,
                                         duckdb::ExpressionState &,
                                         duckdb::Vector &result)
{
  const auto &input= args.data[0];
  if (input.GetVectorType() == duckdb::VectorType::FLAT_VECTOR &&
      duckdb::FlatVector::Validity(input).CheckAllValid(args.size()))
  {
    const auto *values= duckdb::FlatVector::GetData<duckdb::string_t>(input);
    if (std::none_of(values, values + args.size(), [](const auto &value) {
          return value.GetSize() && value.GetData()[value.GetSize() - 1] == ' ';
        }))
    {
      result.Reference(input);
      return;
    }
  }
  duckdb::UnaryExecutor::Execute<duckdb::string_t, duckdb::string_t>(
      args.data[0], result, args.size(), without_trailing_spaces,
      duckdb::FunctionErrors::CANNOT_ERROR);
  duckdb::StringVector::AddHeapReference(result, args.data[0]);
}

/* Whether MariaDB calculates a number as DOUBLE, and not as DECIMAL */
class PlanReals : public PlanColumns<bool>
{
public:
  explicit PlanReals(duckdb::LogicalOperator &plan) : PlanColumns(plan) {}

  bool is_real(const duckdb::Expression &expression,
               const duckdb::LogicalOperator &op) const
  {
    return find(expression, op);
  }

private:
  bool find(const duckdb::Expression &expression,
            const duckdb::LogicalOperator &op) const override
  {
    const auto &type= expression.GetReturnType();
    if (type.id() == duckdb::LogicalTypeId::FLOAT)
      return true;
    if (type.id() != duckdb::LogicalTypeId::DOUBLE)
      return type.id() == duckdb::LogicalTypeId::VARCHAR;
    if (expression.GetExpressionClass() ==
        duckdb::ExpressionClass::BOUND_COLUMN_REF)
      return of_column(expression.Cast<duckdb::BoundColumnRefExpression>(), op);
    if (expression.GetExpressionClass() ==
        duckdb::ExpressionClass::BOUND_CONSTANT)
      return true;
    if (expression.GetExpressionClass() ==
            duckdb::ExpressionClass::BOUND_FUNCTION &&
        !duckdb::BoundCastExpression::IsCast(expression))
    {
      const auto &name= expression.Cast<duckdb::BoundFunctionExpression>()
                            .Function()
                            .GetName();
      bool passes= false;
      for (const char *passing :
           {"+", "-", "*", "/", "%", "mod", "abs", "round", "floor", "ceil",
            "ceiling", "trunc", "truncate", "greatest", "least",
            MARIADB_CAST_MARKER, MARIADB_QUOTIENT, MARIADB_FULL_QUOTIENT,
            MARIADB_EXACT_QUOTIENT, MARIADB_WITH_SCALE, MARIADB_SHOWN})
        passes|= name == duckdb::Identifier(passing);
      /* More than one row in a subquery */
      if (name == duckdb::Identifier("error"))
        return false;
      if (!passes)
        return true;
    }
    if (expression.GetExpressionClass() ==
        duckdb::ExpressionClass::BOUND_WINDOW)
    {
      const auto &operands=
          expression.Cast<duckdb::BoundWindowExpression>().GetChildren();
      return !operands.empty() && find(*operands[0], op);
    }
    bool real= false;
    duckdb::ExpressionIterator::EnumerateChildren(
        expression, [&](const duckdb::Expression &child) {
          real|= child.GetReturnType().IsNumeric() ||
                         duckdb::BoundCastExpression::IsCast(expression)
                     ? find(child, op)
                     : false;
        });
    return real;
  }
  bool of_table(const duckdb::LogicalGet &, size_t) const override
  {
    return true;
  }
  bool merge(bool a, bool b) const override { return a || b; }
};

struct ShownDigits
{
  int digits= UNKNOWN_DIGITS;
};

/* The digits that MariaDB shows of a column, see shown_digits() */
class PlanDigits : public PlanColumns<ShownDigits>
{
public:
  explicit PlanDigits(duckdb::LogicalOperator &plan) : PlanColumns(plan) {}

  int digits(const duckdb::Expression &expression,
             const duckdb::LogicalOperator &op) const
  {
    return find(expression, op).digits;
  }

private:
  ShownDigits find(const duckdb::Expression &expression,
                   const duckdb::LogicalOperator &op) const override
  {
    return {shown_digits(expression, [&](const duckdb::Expression &column) {
      return of_column(column.Cast<duckdb::BoundColumnRefExpression>(), op)
          .digits;
    })};
  }
  ShownDigits of_table(const duckdb::LogicalGet &, size_t) const override
  {
    return {};
  }
  ShownDigits merge(ShownDigits a, ShownDigits b) const override
  {
    return {std::max(a.digits, b.digits)};
  }
};

/*
  Whether MariaDB has an integer as UNSIGNED. DuckDB's type does not tell:
  IFNULL(unsigned, 0) is signed because of the 0.
*/
class PlanUnsigned : public PlanColumns<bool>
{
public:
  explicit PlanUnsigned(duckdb::LogicalOperator &plan) : PlanColumns(plan) {}

  bool is_unsigned(const duckdb::Expression &expression,
                   const duckdb::LogicalOperator &op) const
  {
    return find(expression, op);
  }

private:
  bool find(const duckdb::Expression &expression,
            const duckdb::LogicalOperator &op) const override
  {
    const auto &type= expression.GetReturnType();
    if (!type.IsIntegral())
      return false;
    auto first= [&](const duckdb::vector<duckdb::unique_ptr<duckdb::Expression>>
                        &children) {
      return !children.empty() && find(*children[0], op);
    };
    bool any= false, all= true, some= false;
    auto visit= [&](const duckdb::Expression &child) {
      if (child.GetReturnType().id() == duckdb::LogicalTypeId::BOOLEAN ||
          is_null(child))
        return;
      const bool is= find(child, op);
      some= true;
      any|= is;
      all&= is;
    };
    switch (expression.GetExpressionClass())
    {
    case duckdb::ExpressionClass::BOUND_COLUMN_REF:
      return of_column(expression.Cast<duckdb::BoundColumnRefExpression>(), op);
    case duckdb::ExpressionClass::BOUND_CONSTANT:
      return type.id() == duckdb::LogicalTypeId::UBIGINT;
    case duckdb::ExpressionClass::BOUND_AGGREGATE: {
      const auto &aggregate= expression.Cast<duckdb::BoundAggregateExpression>();
      const auto &name= aggregate.Function().GetName();
      return (name == duckdb::Identifier("min") ||
              name == duckdb::Identifier("max") ||
              name == duckdb::Identifier("first")) &&
             first(aggregate.GetChildren());
    }
    case duckdb::ExpressionClass::BOUND_WINDOW: {
      const auto &window= expression.Cast<duckdb::BoundWindowExpression>();
      return type.IsUnsigned() && first(window.GetChildren());
    }
    case duckdb::ExpressionClass::BOUND_FUNCTION: {
      const auto &function= expression.Cast<duckdb::BoundFunctionExpression>();
      const auto &name= function.Function().GetName();
      if (duckdb::BoundCastExpression::IsCast(expression))
        return first(function.GetChildren());
      if (name == duckdb::Identifier(MARIADB_CAST_MARKER))
        return type.IsUnsigned();
      for (const char *passing : {"+", "-", "*", "%", "//", MARIADB_UNSIGNED})
        if (name == duckdb::Identifier(passing))
        {
          duckdb::ExpressionIterator::EnumerateChildren(expression, visit);
          return any;
        }
      if (name != duckdb::Identifier("greatest") &&
          name != duckdb::Identifier("least"))
        return type.id() == duckdb::LogicalTypeId::UBIGINT;
      break;
    }
    default:
      break;
    }
    /* CASE and COALESCE() */
    duckdb::ExpressionIterator::EnumerateChildren(expression, visit);
    return some && all;
  }
  static bool is_null(const duckdb::Expression &expression)
  {
    if (duckdb::BoundCastExpression::IsCast(expression))
      return is_null(duckdb::BoundCastExpression::Child(
          expression.Cast<duckdb::BoundFunctionExpression>()));
    return expression.GetExpressionClass() ==
               duckdb::ExpressionClass::BOUND_CONSTANT &&
           expression.Cast<duckdb::BoundConstantExpression>()
               .GetValue()
               .IsNull();
  }
  bool of_table(const duckdb::LogicalGet &get, size_t column) const override
  {
    return column < get.returned_types.size() &&
           get.returned_types[column].IsUnsigned();
  }
  bool merge(bool a, bool b) const override { return a && b; }
};

/* Puts expressions in place of the groups of an aggregate */
class GroupReplacer : public duckdb::LogicalOperatorVisitor
{
public:
  explicit GroupReplacer(duckdb::LogicalAggregate &aggregate)
      : m_aggregate(aggregate), m_groups(aggregate.groups.size())
  {
  }
  void replace(size_t group, duckdb::unique_ptr<duckdb::Expression> expression)
  {
    m_groups[group]= std::move(expression);
  }
  void VisitOperator(duckdb::LogicalOperator &op) override
  {
    if (&op != &m_aggregate)
      duckdb::LogicalOperatorVisitor::VisitOperator(op);
  }

protected:
  duckdb::unique_ptr<duckdb::Expression>
  VisitReplace(duckdb::BoundColumnRefExpression &column,
               duckdb::unique_ptr<duckdb::Expression> *) override
  {
    const auto &binding= column.Binding();
    if (binding.table_index != m_aggregate.group_index)
      return nullptr;
    const auto group= binding.column_index.GetIndex();
    if (m_groups[group])
    {
      auto replacement= m_groups[group]->Copy();
      replacement->SetAlias(column.GetAlias());
      return replacement;
    }
    /* A key has another type */
    column.SetReturnType(m_aggregate.groups[group]->GetReturnType());
    return nullptr;
  }

private:
  duckdb::LogicalAggregate &m_aggregate;
  std::vector<duckdb::unique_ptr<duckdb::Expression>> m_groups;
};

static const char *const SORTED_TEXT= "mariadb_sorted_text";

/* 'a' and 'a ' as 'a ', which sorts after 'a' and a tab as in MariaDB */
static void sorted_text_func(duckdb::DataChunk &args,
                             duckdb::ExpressionState &,
                             duckdb::Vector &result)
{
  std::string buffer;
  duckdb::UnaryExecutor::Execute<duckdb::string_t, duckdb::string_t>(
      args.data[0], result, args.size(),
      [&](duckdb::string_t text) {
        const duckdb::string_t key= without_trailing_spaces(text);
        buffer.assign(key.GetData(), key.GetSize());
        buffer+= ' ';
        return duckdb::StringVector::AddString(result, buffer);
      },
      duckdb::FunctionErrors::CANNOT_ERROR);
}

static const char *const TEXT_TO_BIGINT= "mariadb_text_to_bigint";

static void text_to_bigint_func(duckdb::DataChunk &args,
                                duckdb::ExpressionState &,
                                duckdb::Vector &result)
{
  duckdb::UnaryExecutor::Execute<duckdb::string_t, int64_t>(
      args.data[0], result, args.size(), [](duckdb::string_t text) {
        char *end= const_cast<char *>(text.GetData()) + text.GetSize();
        int error;
        return my_strtoll10(text.GetData(), &end, &error);
      });
}

/* A cast to TIMESTAMPTZ from a DATETIME, DATE or string value */
static bool is_local_to_tz_cast(const duckdb::Expression &expr)
{
  if (expr.GetExpressionClass() != duckdb::ExpressionClass::BOUND_FUNCTION ||
      !duckdb::BoundCastExpression::IsCast(expr))
    return false;
  auto &cast= expr.Cast<duckdb::BoundFunctionExpression>();
  if (duckdb::BoundCastExpression::TargetType(cast).id() !=
      duckdb::LogicalTypeId::TIMESTAMP_TZ)
    return false;
  auto source= duckdb::BoundCastExpression::SourceType(cast).id();
  return source == duckdb::LogicalTypeId::TIMESTAMP ||
         source == duckdb::LogicalTypeId::DATE ||
         source == duckdb::LogicalTypeId::VARCHAR;
}

static const duckdb::Expression &cast_child(const duckdb::Expression &cast)
{
  return duckdb::BoundCastExpression::Child(
      cast.Cast<duckdb::BoundFunctionExpression>());
}

/*
  Replaces casts to TIMESTAMPTZ with MariaDB's rules, and compares a
  TIMESTAMP with a DATETIME, DATE or string the MariaDB way: as DATETIME,
  i.e. on the TIMESTAMP's local time in the session zone. DuckDB casts the
  other side to TIMESTAMPTZ instead, which differs for local times that
  DST changes skip or repeat.

  A constant is turned into the exact condition on instants, so the
  TIMESTAMP column is still compared directly and filters on it can be
  pushed into the scan; usually that is one comparison, two only for a
  constant in a repeated hour. Otherwise the TIMESTAMP side is cast to
  local time.
*/
class MariadbCastRewriter : public duckdb::LogicalOperatorVisitor
{
public:
  explicit MariadbCastRewriter(duckdb::ClientContext &context)
      : context_(context)
  {
    duckdb::Value value;
    std::string name= "UTC";
    if (context.TryGetCurrentSetting("TimeZone", value) && !value.IsNull())
      name= value.ToString();
    zone_= find_zone(name);
    if (!zone_)
      zone_= TimeZone::TryCreate("UTC");
  }

  void VisitOperator(duckdb::LogicalOperator &op) override
  {
    const bool is_root= !root_;
    if (is_root)
    {
      root_= &op;
      reals_.emplace(op);
      digits_.emplace(op);
      unsigneds_.emplace(op);
      if (UseDecimalPlan::current().knows_rows)
        largest_.emplace(context_, op);
      if (const auto *used= used_collations())
      {
        collations_.emplace(*used, op);
        find_tables(op);
      }
    }
    op_= &op;
    /*
      A strict sql_mode refuses such text when it writes. A statement with
      collations has none, see duckdb_can_bind().
    */
    if (!used_collations() &&
        (op.type == duckdb::LogicalOperatorType::LOGICAL_UPDATE ||
         op.type == duckdb::LogicalOperatorType::LOGICAL_DELETE ||
         op.type == duckdb::LogicalOperatorType::LOGICAL_INSERT))
      text_as_number_= false;
    use_keys(op);
    if (op.type == duckdb::LogicalOperatorType::LOGICAL_UNION ||
        op.type == duckdb::LogicalOperatorType::LOGICAL_EXCEPT ||
        op.type == duckdb::LogicalOperatorType::LOGICAL_INTERSECT)
      unite_shown(op);
    if (op.type == duckdb::LogicalOperatorType::LOGICAL_EXCEPT ||
        op.type == duckdb::LogicalOperatorType::LOGICAL_INTERSECT)
      note_text_set(op);
    if (op.type == duckdb::LogicalOperatorType::LOGICAL_COMPARISON_JOIN ||
        op.type == duckdb::LogicalOperatorType::LOGICAL_DELIM_JOIN ||
        op.type == duckdb::LogicalOperatorType::LOGICAL_ASOF_JOIN)
    {
      for (auto &cond : op.Cast<duckdb::LogicalComparisonJoin>().conditions)
        if (cond.IsComparison())
        {
          compare_as_local({&cond.LeftReference(), &cond.RightReference()});
          compare_as_double({&cond.LeftReference(), &cond.RightReference()});
          compare_as_int(cond.LeftReference(), cond.RightReference());
          if (cond.GetComparisonType() !=
              duckdb::ExpressionType::COMPARE_NOT_DISTINCT_FROM)
            compare_shown({&cond.LeftReference(), &cond.RightReference()});
          /* The values of outer columns, see is_outer_column() */
          if (cond.GetComparisonType() !=
                  duckdb::ExpressionType::COMPARE_NOT_DISTINCT_FROM ||
              !is_outer_column(cond.GetRHS(), op))
            compare_texts({&cond.LeftReference(), &cond.RightReference()},
                          is_range(cond.GetComparisonType()));
        }
    }
    VisitOperatorChildren(op);
    op_= &op;
    in_condition_= op.type != duckdb::LogicalOperatorType::LOGICAL_PROJECTION &&
                   op.type != duckdb::LogicalOperatorType::
                                  LOGICAL_AGGREGATE_AND_GROUP_BY &&
                   op.type != duckdb::LogicalOperatorType::LOGICAL_WINDOW;
    VisitOperatorExpressions(op);
    if (is_root)
      remove_cast_markers(op);
  }

  void VisitExpression(duckdb::unique_ptr<duckdb::Expression> *expression)
      override
  {
    rewrite_comparison(*expression);
    auto &expr= **expression;
    const bool in_condition= in_condition_;
    in_condition_|= expr.GetReturnType().id() == duckdb::LogicalTypeId::BOOLEAN;
    duckdb::ExpressionIterator::EnumerateChildren(
        expr, [&](duckdb::unique_ptr<duckdb::Expression> &child) {
          VisitExpression(&child);
        });
    in_condition_= in_condition;
    rewrite_cast(*expression);
    rewrite_noted_date(*expression);
    rewrite_time_text(*expression);
    rewrite_condition(*expression);
    rewrite_text_cast(*expression);
    rewrite_time_cast(*expression);
    rewrite_regexp(*expression);
    rewrite_rounded_text(*expression);
    rewrite_collated_comparison(*expression);
    rewrite_collated_function(*expression);
    rewrite_case(*expression);
    rewrite_part(*expression);
    rewrite_rounding(*expression);
    rewrite_unsigned(*expression);
    rewrite_date_sum(*expression);
    rewrite_explicit_cast(*expression);
  }

private:
  using ExprPtr= duckdb::unique_ptr<duckdb::Expression>;

  using Collation= const charset_info_st *;

  ExprPtr call(const char *name, duckdb::vector<ExprPtr> arguments)
  {
    duckdb::FunctionBinder binder(context_);
    return binder.BindScalarFunction(duckdb::Identifier(DEFAULT_SCHEMA),
                                     duckdb::Identifier(name),
                                     std::move(arguments));
  }

  static bool is_text(const duckdb::Expression &expression)
  {
    return expression.GetReturnType().id() == duckdb::LogicalTypeId::VARCHAR;
  }

  /*
    Puts what MariaDB compares or sorts by in place of a text. For a binary
    collation that is the text, with PAD SPACE without its trailing spaces.
  */
  void use_key(ExprPtr &expression, Collation collation, bool sorts= false)
  {
    if (!is_text(*expression))
      return;
    if (!compares_bytes(collation))
    {
      expression= (sorts ? collation_key : equal_key)(context_, *expression,
                                                      collation);
      return;
    }
    duckdb::vector<ExprPtr> text;
    text.push_back(collated_text(*expression).Copy());
    expression= collation->state & MY_CS_NOPAD
                    ? std::move(text[0])
                    : call(sorts ? SORTED_TEXT : WITHOUT_TRAILING_SPACES,
                           std::move(text));
  }

  Collation collation_of(const std::vector<ExprPtr *> &operands) const
  {
    std::vector<const duckdb::Expression *> texts;
    for (const auto *operand : operands)
      texts.push_back(operand->get());
    return collations_->common(texts, *op_);
  }

  void find_tables(duckdb::LogicalOperator &op)
  {
    if (op.type == duckdb::LogicalOperatorType::LOGICAL_GET)
      tables_.push_back(&op.Cast<duckdb::LogicalGet>());
    if (op.type == duckdb::LogicalOperatorType::LOGICAL_MATERIALIZED_CTE)
    {
      const auto &cte= op.Cast<duckdb::LogicalCTE>();
      ctes_.push_back(&cte);
      if (duckdb::StringUtil::StartsWith(cte.ctename.GetIdentifierName(),
                                         "__duckdb_delim_dedup_"))
        outer_values_.push_back(&cte);
    }
    for (auto &child : op.children)
      find_tables(*child);
  }

  /* A column of a DuckDB table, or nullptr */
  duckdb::optional_ptr<duckdb::TableCatalogEntry>
  table_of(const duckdb::Expression &text, duckdb::column_t &column) const
  {
    if (text.GetExpressionClass() != duckdb::ExpressionClass::BOUND_COLUMN_REF)
      return nullptr;
    const auto &binding=
        text.Cast<duckdb::BoundColumnRefExpression>().Binding();
    const auto position= binding.column_index.GetIndex();
    for (const auto *get : tables_)
    {
      const auto &ids= get->GetColumnIds();
      if (get->table_index != binding.table_index)
        continue;
      auto table= get->GetTable();
      if (!table || !table->IsDuckTable() || position >= ids.size() ||
          ids[position].IsVirtualColumn())
        return nullptr;
      column= ids[position].GetPrimaryIndex();
      return table;
    }
    return nullptr;
  }

  /* Another version has another index, see pk_index_exprs() */
  static bool has_weights(const duckdb::Index &index)
  {
    std::string expressions;
    if (index.IsBound())
    {
      const auto &bound= index.Cast<duckdb::BoundIndex>();
      for (duckdb::idx_t i= 0; i < bound.UnboundExpressionCount(); i++)
        expressions+= bound.CopyUnboundExpression(i)->ToString();
    }
    else
      for (const auto &expression :
           index.Cast<duckdb::UnboundIndex>().GetParsedExpressions())
        expressions+= expression->ToString();
    return expressions.find("mariadb_text_key(") != std::string::npos;
  }

  bool is_indexed(const duckdb::Expression &text) const
  {
    return find_index(text, false);
  }

  /* A comparison of this column in its own collation can use the index */
  bool has_text_key(const ExprPtr &text, Collation collation)
  {
    const auto &column= collated_text(*text);
    return !compares_bytes(collation) && find_index(column, true) &&
           collations_->common({&column}, *op_) == collation;
  }

  bool find_index(const duckdb::Expression &text, bool of_text_keys) const
  {
    duckdb::column_t column;
    auto table= table_of(text, column);
    if (!table)
      return false;
    const auto physical=
        table->GetColumn(duckdb::LogicalIndex(column)).Physical().index;
    auto &storage= table->Cast<duckdb::DuckTableEntry>().GetStorage();
    for (const auto &entry :
         storage.GetDataTableInfo()->GetIndexes().IndexEntries())
    {
      const auto index= entry->GetReadHandle<duckdb::Index>();
      const auto &columns= index->GetColumnIds();
      if (std::find(columns.begin(), columns.end(), physical) !=
          columns.end())
        return has_weights(*index.operator->()) == of_text_keys;
    }
    return false;
  }

  bool get_constant(const duckdb::Expression &expression,
                    std::string &text) const
  {
    duckdb::Value value;
    if (!expression.IsFoldable() || !is_text(expression) ||
        !duckdb::ExpressionExecutor::TryEvaluateScalar(context_, expression,
                                                       value) ||
        value.IsNull())
      return false;
    text= duckdb::StringValue::Get(value);
    return true;
  }

  static bool is_ascii(const std::string &text)
  {
    return std::all_of(text.begin(), text.end(),
                       [](unsigned char c) { return c >= ' ' && c < 0x7f; });
  }

  /*
    For ASCII text DuckDB's own functions compare as a collation without case
    does. The statistics of a column tell if it has other text.
  */
  bool compares_like_duckdb(const duckdb::Expression &expression,
                            const std::string &constant,
                            Collation collation) const
  {
    duckdb::column_t column;
    auto table= table_of(collated_text(expression), column);
    if (!table || !is_ascii(constant) || !compares_ascii_by_case(collation))
      return false;
    const auto statistics= table->GetStatistics(context_, column);
    return statistics &&
           statistics->GetStatsType() ==
               duckdb::StatisticsType::STRING_STATS &&
           !duckdb::StringStats::CanContainUnicode(*statistics);
  }

  /*
    text < 'a' as text < 'a ' and text <> 'a': of the texts that start with
    'a' only those with a character before the space, such as a tab, are less.
    DuckDB can compare this with the statistics of a column.
  */
  static bool compare_with_spaces(ExprPtr &expression, const ExprPtr &text,
                                  duckdb::ExpressionType type,
                                  const std::string &constant)
  {
    if ((type != duckdb::ExpressionType::COMPARE_GREATERTHANOREQUALTO &&
         type != duckdb::ExpressionType::COMPARE_LESSTHAN) ||
        (!constant.empty() && constant.back() == ' ') ||
        !is_printable(constant))
      return false;
    auto compare= [&](duckdb::ExpressionType comparison,
                      const std::string &other) {
      return duckdb::BoundComparisonExpression::Create(
          comparison, text->Copy(), literal(other));
    };
    if (type == duckdb::ExpressionType::COMPARE_LESSTHAN)
      expression= conj(duckdb::ExpressionType::CONJUNCTION_AND,
                       compare(type, constant + ' '),
                       compare(duckdb::ExpressionType::COMPARE_NOTEQUAL,
                               constant));
    else
      expression= conj(
          duckdb::ExpressionType::CONJUNCTION_AND, compare(type, constant),
          conj(duckdb::ExpressionType::CONJUNCTION_OR,
               compare(type, constant + ' '),
               compare(duckdb::ExpressionType::COMPARE_EQUAL, constant)));
    return true;
  }

  static ExprPtr literal(const std::string &string)
  {
    return duckdb::make_uniq<duckdb::BoundConstantExpression>(
        duckdb::Value(string));
  }

  static bool is_printable(const std::string &text)
  {
    return std::none_of(text.begin(), text.end(),
                        [](unsigned char c) { return c < ' '; });
  }

  static constexpr size_t MAX_KEY_LOOKUPS= 50;

  std::optional<size_t> max_length(const duckdb::Expression &key)
  {
    if (!UseDecimalPlan::current().knows_rows)
      return {};
    duckdb::column_t column;
    auto table= table_of(key, column);
    if (!table)
      return {};
    const auto statistics= table->GetStatistics(context_, column);
    if (!statistics ||
        statistics->GetStatsType() != duckdb::StatisticsType::STRING_STATS ||
        !duckdb::StringStats::HasMaxStringLength(*statistics))
      return {};
    return duckdb::StringStats::MaxStringLength(*statistics);
  }

  bool padded_lookup(ExprPtr &expression,
                     const std::vector<ExprPtr *> &operands)
  {
    const auto &key= **operands.front();
    if (!is_indexed(key))
      return false;
    const auto length= max_length(key);
    if (!length || *length >= MAX_KEY_LOOKUPS)
      return false;
    const auto limit= *length;
    auto list= duckdb::make_uniq<duckdb::BoundOperatorExpression>(
        duckdb::ExpressionType::COMPARE_IN, duckdb::LogicalType::BOOLEAN);
    auto &children= list->GetChildrenMutable();
    children.push_back(key.Copy());
    for (size_t i= 1; i < operands.size(); i++)
    {
      std::string text;
      if (!get_constant(**operands[i], text))
        return false;
      text.resize(text.find_last_not_of(' ') + 1);
      if (limit < text.size() ||
          limit - text.size() + children.size() > MAX_KEY_LOOKUPS)
        return false;
      for (;;)
      {
        children.push_back(literal(text));
        if (text.size() == limit)
          break;
        text+= ' ';
      }
    }
    expression= std::move(list);
    return true;
  }

  void padded_join(duckdb::LogicalComparisonJoin &join, duckdb::Binder &binder)
  {
    using Type= duckdb::LogicalOperatorType;
    if (join.join_type != duckdb::JoinType::INNER ||
        join.conditions.size() != 1 ||
        join.children[0]->type != Type::LOGICAL_GET ||
        join.children[1]->type != Type::LOGICAL_GET)
      return;
    auto &condition= join.conditions[0];
    if (!condition.IsComparison() ||
        condition.GetComparisonType() != duckdb::ExpressionType::COMPARE_EQUAL ||
        !is_function(condition.LeftReference(), WITHOUT_TRAILING_SPACES) ||
        !is_function(condition.RightReference(), WITHOUT_TRAILING_SPACES))
      return;
    const auto left= join.children[0]->EstimateCardinality(context_);
    const auto right= join.children[1]->EstimateCardinality(context_);
    if (std::max(left, right) <= STANDARD_VECTOR_SIZE ||
        std::min(left, right) > MAX_KEY_LOOKUPS)
      return;
    auto &large= left > right ? condition.LeftReference()
                              : condition.RightReference();
    auto &small= left > right ? condition.RightReference()
                              : condition.LeftReference();
    auto &rows= join.children[left > right ? 1 : 0];
    const auto &key=
        *large->Cast<duckdb::BoundFunctionExpression>().GetChildren()[0];
    if (!is_indexed(key))
      return;
    const auto limit= max_length(key);
    if (!limit || *limit >= MAX_KEY_LOOKUPS ||
        (*limit + 1) * std::min(left, right) > MAX_KEY_LOOKUPS)
      return;
    const auto &other=
        *small->Cast<duckdb::BoundFunctionExpression>().GetChildren()[0];
    const auto width= max_length(other);
    if (!width || *width >= MAX_KEY_LOOKUPS)
      return;
    duckdb::vector<LogicalType> types{LogicalType::VARCHAR};
    duckdb::DataChunk padding;
    padding.Initialize(context_, types, *limit + 1);
    for (size_t i= 0; i <= *limit; i++)
      padding.data[0].Append(duckdb::Value(std::string(i, ' ')));
    auto values= duckdb::make_uniq<duckdb::ColumnDataCollection>(context_, types);
    values->Append(padding);
    auto suffixes= duckdb::make_uniq<duckdb::LogicalColumnDataGet>(
        binder.GenerateTableIndex(), types, std::move(values));
    suffixes->ResolveOperatorTypes();
    duckdb::vector<ExprPtr> parts;
    parts.push_back(std::move(small));
    parts.push_back(column_of(*suffixes, 0));
    large= key.Copy();
    small= call("||", std::move(parts));
    rows= duckdb::LogicalCrossProduct::Create(std::move(rows),
                                             std::move(suffixes));
    join.ResolveOperatorTypes();
  }

  /*
    key = 'a' with an index: the key is in the range from 'a' to 'a!', which
    the index can find, and is 'a' without the spaces. The function counts as
    one that can fail, so DuckDB does not make it a part of the index scan.
  */
  bool compare_with_index(ExprPtr &expression, ExprPtr &left, ExprPtr &right,
                          Collation collation)
  {
    auto type= expression->GetExpressionType();
    const bool flipped= left->IsFoldable();
    ExprPtr &key= flipped ? right : left;
    std::string text;
    if (!get_constant(flipped ? *left : *right, text) || !is_text(*key))
      return false;
    if (flipped)
      type= duckdb::FlipComparisonExpression(type);
    const bool binary= compares_bytes(collation);
    if (type == duckdb::ExpressionType::COMPARE_EQUAL &&
        has_text_key(key, collation))
    {
      expression= duckdb::BoundComparisonExpression::Create(
          type, text_key(context_, *key, collation),
          text_key(context_, flipped ? *left : *right, collation));
      return true;
    }
    if (binary && !(collation->state & MY_CS_NOPAD) &&
        type == duckdb::ExpressionType::COMPARE_EQUAL &&
        padded_lookup(expression, {&key, flipped ? &left : &right}))
      return true;
    if (binary && &collated_text(*key) == key.get() &&
        !(collation->state & MY_CS_NOPAD) &&
        compare_with_spaces(expression, key, type, text))
      return true;
    if (type != duckdb::ExpressionType::COMPARE_EQUAL ||
        !is_indexed(collated_text(*key)) ||
        (!binary && !compares_like_duckdb(*key, text, collation)))
      return false;
    if (collation->state & MY_CS_NOPAD)
      return true;
    if (!binary)
      text= duckdb::StringUtil::Lower(text);
    text.resize(text.find_last_not_of(' ') + 1);
    duckdb::vector<ExprPtr> children;
    children.push_back(key->Copy());
    children.push_back(literal(text));
    auto is_key= call(IS_PADDED_KEY, std::move(children));
    auto range= duckdb::BoundBetweenExpression::Create(
        std::move(key), literal(text), literal(text + '!'), true, false);
    expression= conj(duckdb::ExpressionType::CONJUNCTION_AND,
                     std::move(is_key), std::move(range));
    return true;
  }

  /* True if there is something to compare as text */
  bool compare_texts(const std::vector<ExprPtr *> &operands, bool sorts)
  {
    if (!collations_ || !is_text(**operands[0]))
      return false;
    Collation collation= collation_of(operands);
    if (!sorts && operands.size() == 2 &&
        are_same_enums(**operands[0], **operands[1], collation))
    {
      for (auto *operand : operands)
        *operand= collated_text(**operand).Copy();
      return true;
    }
    for (auto *operand : operands)
      use_key(*operand, collation, sorts);
    return true;
  }

  /* Two columns that are equal only if their text in DuckDB is the same */
  bool are_same_enums(const duckdb::Expression &left,
                      const duckdb::Expression &right, Collation collation)
  {
    const auto *labels= labels_of_both(context_, left, right, *op_);
    if (!labels || labels->size() > 100)
      return false;
    /* A value that is no label is an empty text */
    static const std::string none;
    std::vector<const std::string *> values{&none};
    for (const auto &label : *labels)
      if (!label.empty())
        values.push_back(&label);
    for (size_t i= 0; i < values.size(); i++)
      for (size_t j= 0; j < i; j++)
        if (!is_utf8(collation) ||
            !collation->strnncollsp((const uchar *) values[i]->data(),
                                    values[i]->size(),
                                    (const uchar *) values[j]->data(),
                                    values[j]->size()))
          return false;
    return true;
  }

  static bool is_range(duckdb::ExpressionType type)
  {
    return type != duckdb::ExpressionType::COMPARE_EQUAL &&
           type != duckdb::ExpressionType::COMPARE_NOTEQUAL &&
           type != duckdb::ExpressionType::COMPARE_DISTINCT_FROM &&
           type != duckdb::ExpressionType::COMPARE_NOT_DISTINCT_FROM;
  }

  /* LIKE and LOCATE() */
  void rewrite_collated_function(ExprPtr &expression)
  {
    if (!collations_ || !is_collated_function(*expression))
      return;
    auto &children= expression->Cast<duckdb::BoundFunctionExpression>()
                        .GetChildrenMutable();
    Collation collation= collation_of({&children[0], &children[1]});
    std::string pattern;
    if (!is_function(expression, "locate") &&
        (compares_bytes(collation)
            ? &collated_text(*children[0]) == children[0].get() &&
                  &collated_text(*children[1]) == children[1].get()
            : children.size() == 2 && get_constant(*children[1], pattern) &&
                  compares_like_duckdb(*children[0], pattern, collation)))
      return;
    if (auto function= collated_function(context_, *expression, collation))
      expression= std::move(function);
  }

  /* A subquery in a subquery gets the values in another CTE */
  bool has_outer_column(duckdb::TableIndex index, size_t position) const
  {
    for (const auto *cte : outer_values_)
      if (cte->table_index == index)
        return true;
    for (const auto *cte : ctes_)
      if (cte->table_index == index)
      {
        const auto bindings= cte->children[0]->GetColumnBindings();
        return position < bindings.size() &&
               is_outer_column(duckdb::BoundColumnRefExpression(
                                   LogicalType::VARCHAR, bindings[position]),
                               *cte);
      }
    return false;
  }

  /*
    A column of the outer query in a correlated subquery. DuckDB computes the
    subquery for each value of it and joins them by the exact value.
  */
  bool is_outer_column(const duckdb::Expression &expression,
                       const duckdb::LogicalOperator &op) const
  {
    if (expression.GetExpressionClass() !=
        duckdb::ExpressionClass::BOUND_COLUMN_REF)
      return false;
    const auto &binding=
        expression.Cast<duckdb::BoundColumnRefExpression>().Binding();
    const auto position= binding.column_index.GetIndex();
    for (const auto &child : op.children)
    {
      const duckdb::vector<ExprPtr> *source= nullptr;
      if (child->type == duckdb::LogicalOperatorType::LOGICAL_DELIM_GET &&
          child->Cast<duckdb::LogicalDelimGet>().table_index ==
              binding.table_index)
        return true;
      if (child->type == duckdb::LogicalOperatorType::LOGICAL_CTE_REF)
      {
        const auto &reference= child->Cast<duckdb::LogicalCTERef>();
        if (reference.table_index == binding.table_index)
          return has_outer_column(reference.cte_index, position);
      }
      if (child->type == duckdb::LogicalOperatorType::LOGICAL_PROJECTION &&
          child->Cast<duckdb::LogicalProjection>().table_index ==
              binding.table_index)
        source= &child->expressions;
      else if (child->type == duckdb::LogicalOperatorType::
                                  LOGICAL_AGGREGATE_AND_GROUP_BY &&
               child->Cast<duckdb::LogicalAggregate>().group_index ==
                   binding.table_index)
        source= &child->Cast<duckdb::LogicalAggregate>().groups;
      if (source ? position < source->size() &&
                       is_outer_column(*(*source)[position], *child)
                 : is_outer_column(expression, *child))
        return true;
    }
    return false;
  }

  using Column= std::pair<size_t, size_t>;
  using Equality= std::pair<Column, Column>;

  static std::optional<Column> plain_column(const duckdb::Expression &expression)
  {
    if (expression.GetExpressionClass() !=
        duckdb::ExpressionClass::BOUND_COLUMN_REF)
      return std::nullopt;
    const auto &binding=
        expression.Cast<duckdb::BoundColumnRefExpression>().Binding();
    return Column(binding.table_index.index, binding.column_index.GetIndex());
  }

  static void add_equality(const duckdb::Expression &left,
                           const duckdb::Expression &right,
                           std::vector<Equality> &equal)
  {
    const auto a= plain_column(left), b= plain_column(right);
    /* Equal text can have other bytes */
    if (a && b && left.GetReturnType() == right.GetReturnType() &&
        left.GetReturnType().IsNumeric())
      equal.emplace_back(*a, *b);
  }

  static void find_equalities(const duckdb::Expression &condition,
                              std::vector<Equality> &equal)
  {
    if (condition.GetExpressionType() ==
        duckdb::ExpressionType::CONJUNCTION_AND)
      duckdb::ExpressionIterator::EnumerateChildren(
          condition, [&](const duckdb::Expression &part) {
            find_equalities(part, equal);
          });
    else if (duckdb::BoundComparisonExpression::IsComparison(condition) &&
             condition.GetExpressionType() ==
                 duckdb::ExpressionType::COMPARE_EQUAL)
    {
      const auto &comparison= condition.Cast<duckdb::BoundFunctionExpression>();
      add_equality(duckdb::BoundComparisonExpression::Left(comparison),
                   duckdb::BoundComparisonExpression::Right(comparison), equal);
    }
  }

  /* a = b that is true in every row of the operator */
  static void find_equalities(const duckdb::LogicalOperator &op,
                              std::vector<Equality> &equal)
  {
    if (op.type == duckdb::LogicalOperatorType::LOGICAL_FILTER)
      for (const auto &condition : op.expressions)
        find_equalities(*condition, equal);
    else if (op.type == duckdb::LogicalOperatorType::LOGICAL_COMPARISON_JOIN)
    {
      const auto &join= op.Cast<duckdb::LogicalComparisonJoin>();
      if (join.join_type != duckdb::JoinType::INNER)
        return;
      for (const auto &condition : join.conditions)
        if (condition.IsComparison() &&
            condition.GetComparisonType() ==
                duckdb::ExpressionType::COMPARE_EQUAL)
          add_equality(condition.GetLHS(), condition.GetRHS(), equal);
    }
    else if (op.type != duckdb::LogicalOperatorType::LOGICAL_CROSS_PRODUCT)
      return;
    for (const auto &child : op.children)
      find_equalities(*child, equal);
  }

  /* Whether all columns of the primary key are among these */
  static bool has_primary_key(const duckdb::LogicalGet &get,
                              const std::set<Column> &known)
  {
    const auto table= get.GetTable();
    const auto constraint=
        table && table->IsDuckTable() ? table->GetPrimaryKey() : nullptr;
    if (!constraint)
      return false;
    const auto &ids= get.GetColumnIds();
    const auto keys= constraint->Cast<duckdb::UniqueConstraint>()
                         .GetLogicalIndexes(table->GetColumns());
    return std::all_of(keys.begin(), keys.end(), [&](const auto &key) {
      for (size_t i= 0; i < ids.size(); i++)
        if (!ids[i].IsVirtualColumn() &&
            ids[i].GetPrimaryIndex() == key.index &&
            known.count({get.table_index.index, i}))
          return true;
      return false;
    });
  }

  /*
    GROUP BY id, name with the primary key id: each group has one name, so its
    bytes do as well as its sort key. The same goes for a table that is joined by
    its primary key. These are the columns with one value in each group.
  */
  std::set<Column> determined_columns(const duckdb::LogicalAggregate &op) const
  {
    std::set<Column> known;
    if (op.grouping_sets.size() > 1)
      return known;
    for (const auto &group : op.groups)
      if (const auto column= plain_column(*group))
        if (!is_text(*group))
          known.insert(*column);
    std::vector<Equality> equal;
    for (const auto &child : op.children)
      find_equalities(*child, equal);
    for (size_t before= 0; before != known.size();)
    {
      before= known.size();
      for (const auto &[a, b] : equal)
        if (known.count(a) || known.count(b))
        {
          known.insert(a);
          known.insert(b);
        }
      for (const auto *get : tables_)
      {
        const size_t index= get->table_index.index;
        if (has_primary_key(*get, known))
          for (size_t i= 0; i < get->GetColumnIds().size(); i++)
            known.insert({index, i});
      }
    }
    return known;
  }

  /*
    GROUP BY 'a ': groups by 'a' and returns the text of the first row. With a
    collation DuckDB does the same for its own functions.
  */
  void use_group_keys(duckdb::LogicalAggregate &op)
  {
    for (const auto *cte : outer_values_)
      if (cte->children[0].get() == &op)
        return;
    const auto determined= determined_columns(op);
    GroupReplacer replacer(op);
    duckdb::FunctionBinder binder(context_);
    bool has_keys= false;
    for (duckdb::idx_t i= 0; i < op.groups.size(); i++)
    {
      auto &group= op.groups[i];
      if (!is_text(*group) || is_outer_column(*group, op))
        continue;
      const auto &column= collated_text(*group);
      if (const auto plain= plain_column(column);
          (plain && determined.count(*plain)) ||
          (date_in_text(column) && compares_ascii_by_case(collation_of({&group}))))
      {
        if (&column != group.get())
          group= column.Copy();
        continue;
      }
      has_keys= true;
      const ExprPtr text= group->Copy();
      use_key(group, collation_of({&group}));
      if (&without_collation(*text) != text.get())
        continue;
      const LogicalType type= text->GetReturnType();
      duckdb::vector<ExprPtr> arguments;
      arguments.push_back(text->Copy());
      ExprPtr first= duckdb::make_uniq<duckdb::BoundColumnRefExpression>(
          type, duckdb::ColumnBinding(
                    op.aggregate_index,
                    duckdb::ProjectionIndex(op.expressions.size())));
      op.expressions.push_back(binder.BindAggregateFunction(
          duckdb::FirstFunctionGetter::GetFunction(type), std::move(arguments),
          nullptr, duckdb::AggregateType::NON_DISTINCT));
      /* NULL in the totals of a ROLLUP */
      if (op.grouping_sets.size() > 1)
      {
        auto is_null= duckdb::make_uniq<duckdb::BoundOperatorExpression>(
            duckdb::ExpressionType::OPERATOR_IS_NULL, LogicalType::BOOLEAN);
        is_null->GetChildrenMutable().push_back(
            duckdb::make_uniq<duckdb::BoundColumnRefExpression>(
                group->GetReturnType(),
                duckdb::ColumnBinding(op.group_index,
                                      duckdb::ProjectionIndex(i))));
        first= duckdb::make_uniq<duckdb::BoundCaseExpression>(
            std::move(is_null),
            duckdb::make_uniq<duckdb::BoundConstantExpression>(
                duckdb::Value(type)),
            std::move(first));
      }
      replacer.replace(i, std::move(first));
    }
    if (has_keys)
      replacer.VisitOperator(*root_);
  }

  /*
    DuckDB makes MAX(text) to arg_max(text, key) for a collation without case.
    One with case is binary there, and a _bin one can still have PAD SPACE.
  */
  duckdb::unique_ptr<duckdb::BoundAggregateExpression>
  max_by_key(const duckdb::Identifier &name,
             const duckdb::vector<ExprPtr> &children)
  {
    const bool is_max= name == duckdb::Identifier("max");
    if ((!is_max && name != duckdb::Identifier("min")) ||
        children.size() != 1 || !is_text(*children[0]))
      return nullptr;
    Collation collation=
        collations_->common({children[0].get()}, *op_);
    if (compares_bytes(collation) && collation->state & MY_CS_NOPAD)
      return nullptr;
    duckdb::vector<duckdb::pair<duckdb::Identifier, ExprPtr>> arguments;
    arguments.emplace_back(duckdb::Identifier(), children[0]->Copy());
    arguments.emplace_back(duckdb::Identifier(), children[0]->Copy());
    const auto &function=
        duckdb::Catalog::GetSystemCatalog(context_)
            .GetEntry<duckdb::AggregateFunctionCatalogEntry>(
                context_,
                duckdb::QualifiedName(
                    duckdb::Identifier(SYSTEM_CATALOG),
                    duckdb::Identifier(DEFAULT_SCHEMA),
                    duckdb::Identifier(is_max ? "arg_max" : "arg_min")));
    duckdb::ErrorData error;
    auto bound= duckdb::FunctionBinder(context_).BindAggregateFunction(
        function, std::move(arguments), error);
    if (error.HasError())
      error.Throw();
    return bound;
  }

  /* The keys of GROUP BY, DISTINCT, ORDER BY and window functions */
  void use_keys(duckdb::LogicalOperator &op)
  {
    if (!collations_)
      return;
    auto use= [&](ExprPtr &key, bool sorts) {
      if (is_text(*key) && !is_outer_column(*key, op))
        use_key(key, collation_of({&key}), sorts);
    };
    if (op.type == duckdb::LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY)
      use_group_keys(op.Cast<duckdb::LogicalAggregate>());
    else if (op.type == duckdb::LogicalOperatorType::LOGICAL_DISTINCT)
      for (auto &target : op.Cast<duckdb::LogicalDistinct>().distinct_targets)
        use(target, false);
    else if (op.type == duckdb::LogicalOperatorType::LOGICAL_ORDER_BY)
      for (auto &order : op.Cast<duckdb::LogicalOrder>().orders)
        use(order.expression, true);
    /* MAX() is arg_max(text, key) */
    auto use_in_function= [&](const duckdb::Identifier &name, bool distinct,
                              duckdb::vector<ExprPtr> &children) {
      if ((name == duckdb::Identifier("arg_min") ||
           name == duckdb::Identifier("arg_max")) &&
          children.size() == 2)
        use(children[1], true);
      else if (name == duckdb::Identifier(MARIADB_CONCAT_DISTINCT))
        use(children[2], false);
      else if (distinct && name == duckdb::Identifier("count"))
        for (auto &child : children)
          use(child, false);
    };
    duckdb::LogicalOperatorVisitor::EnumerateExpressions(
        op, [&](ExprPtr *expression) {
          if ((*expression)->GetExpressionClass() ==
              duckdb::ExpressionClass::BOUND_WINDOW)
          {
            auto &window= (*expression)->Cast<duckdb::BoundWindowExpression>();
            for (auto &partition : window.PartitionsMutable())
              use(partition, false);
            for (auto &order : window.OrderByMutable())
              use(order.expression, true);
            if (window.AggregateFunction())
              if (auto by_key= max_by_key(window.AggregateFunction()->GetName(),
                                          window.GetChildren()))
              {
                window.AggregateFunctionMutable()=
                    duckdb::make_uniq<duckdb::BoundAggregateFunction>(
                        by_key->Function());
                window.BindInfoMutable()= std::move(by_key->BindInfoMutable());
                window.GetChildrenMutable()=
                    std::move(by_key->GetChildrenMutable());
              }
            if (const auto &aggregate= window.AggregateFunction())
              use_in_function(aggregate->GetName(), window.Distinct(),
                              window.GetChildrenMutable());
          }
          else if ((*expression)->GetExpressionClass() ==
                   duckdb::ExpressionClass::BOUND_AGGREGATE)
          {
            {
              const auto &aggregate=
                  (*expression)->Cast<duckdb::BoundAggregateExpression>();
              if (auto by_key= max_by_key(aggregate.Function().GetName(),
                                          aggregate.GetChildren()))
                *expression= std::move(by_key);
            }
            auto &aggregate=
                (*expression)->Cast<duckdb::BoundAggregateExpression>();
            use_in_function(aggregate.Function().GetName(),
                            aggregate.IsDistinct(),
                            aggregate.GetChildrenMutable());
            if (aggregate.GetOrderBysMutable())
              for (auto &order : aggregate.GetOrderBysMutable()->orders)
                if (!aggregate.IsDistinct())
                  use(order.expression, true);
            sort_distinct_texts(*expression);
          }
        });
  }

  static bool prints_as_duckdb(const LogicalType &type)
  {
    return type.IsIntegral() || type.id() == duckdb::LogicalTypeId::DECIMAL ||
           type.id() == duckdb::LogicalTypeId::DATE;
  }

  /*
    GROUP_CONCAT(DISTINCT a ORDER BY a): DuckDB would sort all rows, also equal
    ones, before the function sees them
  */
  void sort_distinct_texts(ExprPtr &expression)
  {
    auto &aggregate= expression->Cast<duckdb::BoundAggregateExpression>();
    if (aggregate.Function().GetName() !=
            duckdb::Identifier(MARIADB_CONCAT_DISTINCT) ||
        !aggregate.GetOrderBys() || aggregate.GetOrderBys()->orders.empty())
      return;
    /* All of them are the same, see finalize_group_concat() */
    auto &order= aggregate.GetOrderBysMutable()->orders[0];
    /* Of texts that are equal by their collation the first one counts */
    const auto type= order.expression->GetReturnType().id();
    const bool is_text= type == duckdb::LogicalTypeId::VARCHAR ||
                        type == duckdb::LogicalTypeId::BLOB;
    duckdb::vector<duckdb::pair<duckdb::Identifier, ExprPtr>> arguments;
    /* Equal numbers have the same sort key */
    for (size_t i= 0; i < (is_text ? 3 : 2); i++)
    {
      const duckdb::Expression *child= aggregate.GetChildren()[i].get();
      if (!is_text && !i && duckdb::BoundCastExpression::IsCast(*child) &&
          prints_as_duckdb(cast_child(*child).GetReturnType()))
        child= &cast_child(*child);
      arguments.emplace_back(duckdb::Identifier(), child->Copy());
    }
    const auto &number= arguments[0].second->GetReturnType();
    if (order.type == duckdb::OrderType::DESCENDING ||
        !number.IsIntegral() || number.id() == duckdb::LogicalTypeId::UBIGINT ||
        number.InternalType() == duckdb::PhysicalType::INT128 ||
        number.InternalType() == duckdb::PhysicalType::UINT128)
    {
      duckdb::vector<ExprPtr> key;
      key.push_back(order.expression->Copy());
      key.push_back(duckdb::make_uniq<duckdb::BoundConstantExpression>(
          duckdb::Value(order.type == duckdb::OrderType::DESCENDING
                            ? "DESC NULLS LAST"
                            : "ASC NULLS LAST")));
      arguments.emplace_back(duckdb::Identifier(),
                             call("create_sort_key", std::move(key)));
    }
    const auto &function=
        duckdb::Catalog::GetSystemCatalog(context_)
            .GetEntry<duckdb::AggregateFunctionCatalogEntry>(
                context_,
                duckdb::QualifiedName(
                    duckdb::Identifier(SYSTEM_CATALOG),
                    duckdb::Identifier(DEFAULT_SCHEMA),
                    duckdb::Identifier(MARIADB_CONCAT_SORTED)));
    duckdb::ErrorData error;
    auto bound= duckdb::FunctionBinder(context_).BindAggregateFunction(
        function, std::move(arguments), error,
        std::move(aggregate.GetFilterMutable()));
    if (error.HasError())
      error.Throw();
    bound->SetAlias(expression->GetAlias());
    expression= std::move(bound);
  }

  /* Text of a column that DuckDB converts to a number or a condition */
  bool is_text_as_number(const duckdb::Expression &expr)
  {
    if (!text_as_number_ ||
        expr.GetExpressionClass() != duckdb::ExpressionClass::BOUND_FUNCTION ||
        !duckdb::BoundCastExpression::IsCast(expr))
      return false;
    auto &cast= expr.Cast<duckdb::BoundFunctionExpression>();
    const auto &target= duckdb::BoundCastExpression::TargetType(cast);
    return (target.IsNumeric() ||
            target.id() == duckdb::LogicalTypeId::BOOLEAN) &&
           duckdb::BoundCastExpression::SourceType(cast).id() ==
               duckdb::LogicalTypeId::VARCHAR &&
           !cast_child(cast).IsFoldable();
  }

  ExprPtr column_to_double(ExprPtr expression)
  {
    auto &cast= expression->Cast<duckdb::BoundFunctionExpression>();
    return text_as_double(
        std::move(duckdb::BoundCastExpression::ChildMutable(cast)));
  }

  ExprPtr text_as_double(ExprPtr text)
  {
    duckdb::vector<ExprPtr> children;
    children.push_back(std::move(text));
    duckdb::FunctionBinder binder(context_);
    return binder.BindScalarFunction(duckdb::Identifier(DEFAULT_SCHEMA),
                                     duckdb::Identifier(TEXT_TO_DOUBLE),
                                     std::move(children));
  }

  /* A number that DuckDB rounds to compare it with a FLOAT column */
  static bool is_cut_to_float(const duckdb::Expression &expr)
  {
    if (expr.GetExpressionClass() != duckdb::ExpressionClass::BOUND_FUNCTION ||
        !duckdb::BoundCastExpression::IsCast(expr))
      return false;
    auto &cast= expr.Cast<duckdb::BoundFunctionExpression>();
    return duckdb::BoundCastExpression::TargetType(cast).id() ==
               duckdb::LogicalTypeId::FLOAT &&
           duckdb::BoundCastExpression::SourceType(cast).IsNumeric();
  }

  ExprPtr without_float(ExprPtr expression)
  {
    return std::move(duckdb::BoundCastExpression::ChildMutable(
        expression->Cast<duckdb::BoundFunctionExpression>()));
  }

  /* MariaDB compares text with a number as DOUBLE: '5abc' = 5 */
  bool compare_as_double(const std::vector<ExprPtr *> &operands)
  {
    bool found= false;
    double number;
    for (auto *op : operands)
      found|= is_text_as_number(**op) || is_cut_to_float(**op) ||
              number_as_text(**op) != nullptr ||
              (text_as_number_ &&
               is_compared_as_double(context_, **op, &number));
    if (!found)
      return false;
    for (auto *op : operands)
      if (is_text_as_number(**op))
        *op= column_to_double(std::move(*op));
      else if (const auto *value= number_as_text(**op))
        *op= duckdb::BoundCastExpression::AddCastToType(
            context_, value->Copy(), LogicalType::DOUBLE);
      else if ((*op)->GetReturnType().id() == duckdb::LogicalTypeId::VARCHAR)
        *op= text_as_double(without_collation(**op).Copy());
      else if (is_cut_to_float(**op))
        *op= duckdb::BoundCastExpression::AddCastToType(
            context_, without_float(std::move(*op)), LogicalType::DOUBLE);
      else if (is_compared_as_double(context_, **op, &number))
        *op= duckdb::make_uniq<duckdb::BoundConstantExpression>(
            duckdb::Value::DOUBLE(number));
      else
        *op= duckdb::BoundCastExpression::AddCastToType(
            context_, std::move(*op), LogicalType::DOUBLE);
    return true;
  }

  /*
    CAST(text AS SIGNED or DECIMAL) takes the number that the text starts with.
    Text that is a number as a whole keeps all its digits.
  */
  void rewrite_text_cast(ExprPtr &expression)
  {
    if (!is_text_as_number(*expression) ||
        duckdb::BoundCastExpression::IsTryCast(
            expression->Cast<duckdb::BoundFunctionExpression>()))
      return;
    const LogicalType type= expression->GetReturnType();
    const bool integer= type.IsIntegral();
    auto text= duckdb::BoundCastExpression::ChildMutable(
                   expression->Cast<duckdb::BoundFunctionExpression>())
                   ->Copy();
    duckdb::FunctionBinder binder(context_);
    duckdb::vector<ExprPtr> children;
    children.push_back(text->Copy());
    auto number= binder.BindScalarFunction(
        duckdb::Identifier(DEFAULT_SCHEMA),
        duckdb::Identifier(integer ? TEXT_TO_BIGINT : TEXT_TO_DOUBLE),
        std::move(children));
    number= duckdb::BoundCastExpression::AddCastToType(
        context_, std::move(number), type);
    if (integer)
    {
      expression= std::move(number);
      return;
    }
    auto whole= duckdb::make_uniq<duckdb::BoundOperatorExpression>(
        duckdb::ExpressionType::OPERATOR_COALESCE, type);
    whole->GetChildrenMutable().push_back(
        duckdb::BoundCastExpression::AddCastToType(context_, std::move(text),
                                                   type, true));
    whole->GetChildrenMutable().push_back(std::move(number));
    expression= std::move(whole);
  }

  ExprPtr original_date(const duckdb::Expression &text)
  {
    if (const auto *date= date_in_text(text))
      return date->Copy();
    if (op_->type != duckdb::LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY ||
        op_->children[0]->type != duckdb::LogicalOperatorType::LOGICAL_PROJECTION)
      return nullptr;
    auto &select= op_->children[0]->Cast<duckdb::LogicalProjection>();
    const auto column= plain_column(text);
    if (!column || column->first != select.table_index.index)
      return nullptr;
    const auto *date= date_in_text(*select.expressions[column->second]);
    if (!date)
      return nullptr;
    const duckdb::ProjectionIndex position(select.expressions.size());
    select.expressions.push_back(date->Copy());
    return duckdb::make_uniq<duckdb::BoundColumnRefExpression>(
        LogicalType::DATE, duckdb::ColumnBinding(select.table_index, position));
  }

  /* A row that the statement drops may have text that is no date */
  void rewrite_time_cast(ExprPtr &expression)
  {
    if (!is_text_as_time(*expression) ||
        expression->GetReturnType().id() == duckdb::LogicalTypeId::TIMESTAMP_TZ ||
        duckdb::BoundCastExpression::IsTryCast(
            expression->Cast<duckdb::BoundFunctionExpression>()))
      return;
    auto text= duckdb::BoundCastExpression::ChildMutable(
                   expression->Cast<duckdb::BoundFunctionExpression>())
                   ->Copy();
    if (collations_ &&
        expression->GetReturnType().id() == duckdb::LogicalTypeId::DATE)
      if (auto date= original_date(*text))
      {
        date->SetAlias(expression->GetAlias());
        expression= std::move(date);
        return;
      }
    expression= duckdb::BoundCastExpression::AddCastToType(
        context_, std::move(text), expression->GetReturnType(), true);
  }

  /*
    DuckDB does not calculate a date that it compares with 10:00, for no date has
    this time. Its warning would be lost then, see WarningNotes.
  */
  void rewrite_noted_date(ExprPtr &expression)
  {
    if (expression->GetReturnType().id() != duckdb::LogicalTypeId::TIMESTAMP ||
        expression->GetExpressionClass() !=
            duckdb::ExpressionClass::BOUND_FUNCTION ||
        !duckdb::BoundCastExpression::IsCast(*expression))
      return;
    auto &noted= duckdb::BoundCastExpression::ChildMutable(
        expression->Cast<duckdb::BoundFunctionExpression>());
    if (!is_function(noted, MARIADB_NOTED_NULL) ||
        noted->GetReturnType().id() != duckdb::LogicalTypeId::DATE)
      return;
    duckdb::vector<ExprPtr> arguments= std::move(arguments_of(noted));
    arguments[0]= duckdb::BoundCastExpression::AddCastToType(
        context_, std::move(arguments[0]), LogicalType::TIMESTAMP);
    expression= call(MARIADB_NOTED_NULL, std::move(arguments));
  }

  /* CONCAT(NOW()): the text of a time in DuckDB has the offset of its zone */
  void rewrite_time_text(ExprPtr &expression)
  {
    if (expression->GetReturnType().id() != duckdb::LogicalTypeId::VARCHAR ||
        expression->GetExpressionClass() !=
            duckdb::ExpressionClass::BOUND_FUNCTION ||
        !duckdb::BoundCastExpression::IsCast(*expression))
      return;
    auto &child= duckdb::BoundCastExpression::ChildMutable(
        expression->Cast<duckdb::BoundFunctionExpression>());
    const auto source= child->GetReturnType().id();
    if (source != duckdb::LogicalTypeId::TIMESTAMP_TZ &&
        source != duckdb::LogicalTypeId::TIME_TZ)
      return;
    auto local= duckdb::BoundCastExpression::AddCastToType(
        context_, child->Copy(),
        source == duckdb::LogicalTypeId::TIME_TZ ? LogicalType::TIME
                                                 : LogicalType::TIMESTAMP);
    expression= duckdb::BoundCastExpression::AddCastToType(
        context_, std::move(local), expression->GetReturnType());
  }

  static const duckdb::Identifier *function_name(const ExprPtr &expression)
  {
    return expression->GetExpressionClass() ==
                   duckdb::ExpressionClass::BOUND_FUNCTION
               ? &expression->Cast<duckdb::BoundFunctionExpression>()
                      .Function()
                      .GetName()
               : nullptr;
  }

  static bool is_function(const ExprPtr &expression, std::string_view name)
  {
    const auto *function= function_name(expression);
    if (!function)
      return false;
    const auto &actual= function->GetIdentifierName();
    return duckdb::StringUtil::CIEquals(actual.data(), actual.size(),
                                        name.data(), name.size());
  }

  static duckdb::vector<ExprPtr> &arguments_of(ExprPtr &expression)
  {
    return expression->Cast<duckdb::BoundFunctionExpression>()
        .GetChildrenMutable();
  }

  void rewrite_case(ExprPtr &expression)
  {
    if (collations_ &&
        (is_function(expression, MARIADB_LOWER) ||
         is_function(expression, MARIADB_UPPER)) &&
        arguments_of(expression).size() == 1)
      expression= collated_case(context_, *expression,
                                collation_of({&arguments_of(expression)[0]}));
  }

  bool is_constant_in(const ExprPtr &expression, int64_t least,
                      int64_t most) const
  {
    duckdb::Value value;
    return expression->IsFoldable() &&
           duckdb::ExpressionExecutor::TryEvaluateScalar(context_, *expression,
                                                         value) &&
           !value.IsNull() && value.DefaultTryCastAs(LogicalType::BIGINT) &&
           value.GetValue<int64_t>() >= least &&
           value.GetValue<int64_t>() <= most;
  }

  /* DuckDB counts negative positions and lengths in other ways */
  void rewrite_part(ExprPtr &expression)
  {
    const bool is_left= is_function(expression, "left"),
               is_right= is_function(expression, "right");
    if ((!is_left && !is_right && !is_function(expression, "substr") &&
         !is_function(expression, "substring")) ||
        !is_text(*arguments_of(expression)[0]))
      return;
    auto &arguments= arguments_of(expression);
    if (is_left || is_right)
    {
      if (is_constant_in(arguments[1], 0, INT32_MAX))
        return;
      if (is_left)
        arguments.insert(arguments.begin() + 1,
                         duckdb::make_uniq<duckdb::BoundConstantExpression>(
                             duckdb::Value::BIGINT(1)));
      expression=
          call(is_left ? MARIADB_SUBSTR : MARIADB_RIGHT, std::move(arguments));
      return;
    }
    if (is_constant_in(arguments[1], 1, INT32_MAX) &&
        (arguments.size() < 3 || is_constant_in(arguments[2], 0, INT32_MAX)))
      return;
    if (arguments.size() < 3)
      arguments.push_back(duckdb::make_uniq<duckdb::BoundConstantExpression>(
          duckdb::Value::BIGINT(INT64_MAX)));
    expression= call(MARIADB_SUBSTR, std::move(arguments));
  }

  static bool rounds_long(ExprPtr &round)
  {
    const auto &arguments= arguments_of(round);
    const LogicalType &result= round->GetReturnType();
    if (arguments.size() != 2 ||
        result.id() != duckdb::LogicalTypeId::DECIMAL ||
        arguments[1]->GetExpressionClass() !=
            duckdb::ExpressionClass::BOUND_CONSTANT)
      return false;
    const LogicalType &type= arguments[0]->GetReturnType();
    const auto &digits=
        arguments[1]->Cast<duckdb::BoundConstantExpression>().GetValue();
    return !digits.IsNull() && digits.GetValue<int32_t>() >= 0 &&
           type.InternalType() == duckdb::PhysicalType::INT128 &&
           type.id() == duckdb::LogicalTypeId::DECIMAL &&
           digits.GetValue<int32_t>() < duckdb::DecimalType::GetScale(type) &&
           result == LogicalType::DECIMAL(duckdb::DecimalType::GetWidth(type),
                                          digits.GetValue<int32_t>());
  }

  /* A DOUBLE column is not exact, and MariaDB takes it as it is */
  void rewrite_rounding(ExprPtr &expression)
  {
    if (is_function(expression, "round") && rounds_long(expression))
    {
      expression= call(MARIADB_ROUND_LONG, std::move(arguments_of(expression)));
      return;
    }
    if (duckdb::BoundCastExpression::IsCast(*expression))
    {
      auto &child= duckdb::BoundCastExpression::ChildMutable(
          expression->Cast<duckdb::BoundFunctionExpression>());
      if (expression->GetReturnType().id() != duckdb::LogicalTypeId::BIGINT ||
          child->GetReturnType().id() != duckdb::LogicalTypeId::DOUBLE ||
          !reals_->is_real(*child, *op_))
        return;
      duckdb::vector<ExprPtr> arguments;
      arguments.push_back(std::move(child));
      child= call(MARIADB_ROUND_REAL, std::move(arguments));
      return;
    }
    const char *real= is_function(expression, "round")   ? MARIADB_ROUND_REAL
                      : is_function(expression, "floor") ? MARIADB_FLOOR_REAL
                      : is_function(expression, "ceil") ||
                              is_function(expression, "ceiling")
                          ? MARIADB_CEIL_REAL
                          : nullptr;
    if (real && expression->GetReturnType().id() ==
                    duckdb::LogicalTypeId::DOUBLE &&
        reals_->is_real(*arguments_of(expression)[0], *op_))
      expression= call(real, std::move(arguments_of(expression)));
  }

  /*
    MariaDB stops at a difference of UNSIGNED numbers below 0, and so does the
    function, but not in a condition: DuckDB calculates it for rows that
    another condition excludes.
  */
  void rewrite_unsigned(ExprPtr &expression)
  {
    const bool is_difference= is_function(expression, "-");
    if (!used_collations() || in_condition_ ||
        (is_difference ? !used_collations()->checks_unsigned
                       : !is_function(expression, "+") &&
                             !is_function(expression, "*")) ||
        arguments_of(expression).size() != 2 ||
        !expression->GetReturnType().IsIntegral() ||
        expression->GetReturnType().IsUnsigned() ||
        !unsigneds_->is_unsigned(*expression, *op_))
      return;
    if (!is_difference &&
        std::all_of(arguments_of(expression).begin(),
                    arguments_of(expression).end(),
                    [](const ExprPtr &operand) {
                      return cannot_be_negative(*operand);
                    }))
      return;
    duckdb::vector<ExprPtr> arguments;
    arguments.push_back(std::move(expression));
    expression= call(MARIADB_UNSIGNED, std::move(arguments));
  }

  static bool cannot_be_negative(const duckdb::Expression &expression)
  {
    if (duckdb::BoundCastExpression::IsCast(expression))
      return cannot_be_negative(duckdb::BoundCastExpression::Child(
          expression.Cast<duckdb::BoundFunctionExpression>()));
    if (expression.GetExpressionClass() ==
        duckdb::ExpressionClass::BOUND_CONSTANT)
    {
      const auto &value=
          expression.Cast<duckdb::BoundConstantExpression>().GetValue();
      return value.IsNull() || value.GetValue<double>() >= 0;
    }
    return expression.GetReturnType().IsUnsigned();
  }

  /*
    CAST(1000 AS DECIMAL(5,2)) is 999.99, the largest one. An UNSIGNED number
    becomes a SIGNED one of the same bits.
  */
  void rewrite_explicit_cast(ExprPtr &expression)
  {
    if (!is_function(expression, MARIADB_CAST_MARKER))
      return;
    auto &cast= arguments_of(expression)[0];
    if (!duckdb::BoundCastExpression::IsCast(*cast))
      return;
    const LogicalType type= cast->GetReturnType();
    const bool to_decimal= type.id() == duckdb::LogicalTypeId::DECIMAL;
    const ExprPtr number=
        duckdb::BoundCastExpression::Child(
            cast->Cast<duckdb::BoundFunctionExpression>())
            .Copy();
    if ((!to_decimal && type.id() != duckdb::LogicalTypeId::BIGINT) ||
        !number->GetReturnType().IsNumeric())
      return;
    auto constant= [](const duckdb::Value &value) -> ExprPtr {
      return duckdb::make_uniq<duckdb::BoundConstantExpression>(value);
    };
    ExprPtr largest, smallest;
    if (to_decimal)
    {
      const auto width= duckdb::DecimalType::GetWidth(type);
      const std::string digits(width, '9');
      const duckdb::hugeint_t limit=
          duckdb::Hugeint::POWERS_OF_TEN[width] - duckdb::hugeint_t(1);
      largest= constant(duckdb::Value::DECIMAL(
          limit, width, duckdb::DecimalType::GetScale(type)));
      smallest= constant(duckdb::Value::DECIMAL(
          -limit, width, duckdb::DecimalType::GetScale(type)));
      for (auto *limit : {&largest, &smallest})
        *limit= duckdb::BoundCastExpression::AddCastToType(
            context_, std::move(*limit), type);
    }
    else if (number->GetReturnType().id() == duckdb::LogicalTypeId::UBIGINT)
    {
      duckdb::vector<ExprPtr> arguments;
      arguments.push_back(duckdb::BoundCastExpression::AddCastToType(
          context_, number->Copy(), LogicalType::HUGEINT));
      arguments.push_back(constant(
          duckdb::Value::HUGEINT(duckdb::hugeint_t(1, 0))));
      largest= duckdb::BoundCastExpression::AddCastToType(
          context_, call("-", std::move(arguments)), type);
      smallest= constant(duckdb::Value::BIGINT(0));
    }
    else
    {
      largest= constant(duckdb::Value::BIGINT(INT64_MAX));
      smallest= constant(duckdb::Value::BIGINT(INT64_MIN));
    }
    ExprPtr zero= duckdb::BoundCastExpression::AddCastToType(
        context_, constant(duckdb::Value::INTEGER(0)), number->GetReturnType());
    ExprPtr is_less= duckdb::BoundComparisonExpression::Create(
        duckdb::ExpressionType::COMPARE_LESSTHAN, number->Copy(), zero->Copy());
    ExprPtr is_greater= duckdb::BoundComparisonExpression::Create(
        duckdb::ExpressionType::COMPARE_GREATERTHAN, number->Copy(),
        std::move(zero));
    ExprPtr limit= duckdb::make_uniq<duckdb::BoundCaseExpression>(
        std::move(is_less), std::move(smallest),
        constant(duckdb::Value(type)));
    limit= duckdb::make_uniq<duckdb::BoundCaseExpression>(
        std::move(is_greater), std::move(largest), std::move(limit));
    auto fitting= duckdb::make_uniq<duckdb::BoundOperatorExpression>(
        duckdb::ExpressionType::OPERATOR_COALESCE, type);
    fitting->GetChildrenMutable().push_back(
        duckdb::BoundCastExpression::AddCastToType(context_, number->Copy(),
                                                   type, true));
    fitting->GetChildrenMutable().push_back(std::move(limit));
    cast= std::move(fitting);
  }

  /*
    '9999-12-31' + INTERVAL 1 DAY. Other statements write dates such as
    '2001-00-05' as sums.
  */
  void rewrite_date_sum(ExprPtr &expression)
  {
    if (!collations_)
      return;
    bool is_sum= false;
    for (const char *name :
         {"+", "-", "duckdb_native_add", "duckdb_native_subtract", "addtime",
          "subtime"})
      is_sum|= is_function(expression, name);
    const auto type= expression->GetReturnType().id();
    if (!is_sum || (type != duckdb::LogicalTypeId::DATE &&
                    type != duckdb::LogicalTypeId::TIMESTAMP &&
                    type != duckdb::LogicalTypeId::TIMESTAMP_TZ))
      return;
    duckdb::vector<ExprPtr> arguments;
    arguments.push_back(std::move(expression));
    expression= call(MARIADB_DATE_IN_RANGE, std::move(arguments));
  }



  /* ROUND(price, 4) has the 2 digits of the price in DuckDB */
  void add_zeros(ExprPtr &argument)
  {
    const auto &type= argument->GetReturnType();
    if (type.id() != duckdb::LogicalTypeId::DECIMAL ||
        !is_function(argument, "round") || arguments_of(argument).size() != 2)
      return;
    duckdb::Value value;
    const auto &digits= arguments_of(argument)[1];
    if (!digits->IsFoldable() ||
        !duckdb::ExpressionExecutor::TryEvaluateScalar(context_, *digits,
                                                       value) ||
        value.IsNull())
      return;
    const int more= std::min(value.GetValue<int32_t>(), 38) -
                    duckdb::DecimalType::GetScale(type);
    if (more > 0)
      argument= duckdb::BoundCastExpression::AddCastToType(
          context_, std::move(argument),
          LogicalType::DECIMAL(
              std::min(duckdb::DecimalType::GetWidth(type) + more, 38),
              duckdb::DecimalType::GetScale(type) + more));
  }

  /* CONCAT(ROUND(a/3, 2), '%') */
  void rewrite_rounded_text(ExprPtr &expression)
  {
    auto print= [&](ExprPtr &argument) {
      add_zeros(argument);
      if (argument->GetReturnType().id() ==
              duckdb::LogicalTypeId::TIMESTAMP_TZ ||
          argument->GetReturnType().id() == duckdb::LogicalTypeId::TIME_TZ)
      {
        argument= duckdb::BoundCastExpression::AddCastToType(
            context_, std::move(argument), LogicalType::VARCHAR);
        rewrite_time_text(argument);
        return;
      }
      if (argument->GetReturnType().id() != duckdb::LogicalTypeId::DOUBLE ||
          argument->GetExpressionClass() !=
              duckdb::ExpressionClass::BOUND_FUNCTION)
        return;
      auto &round= argument->Cast<duckdb::BoundFunctionExpression>();
      if ((!is_function(argument, "round") &&
           !is_function(argument, MARIADB_ROUND_REAL)) ||
          round.GetChildren().size() != 2 ||
          !round.GetChildren()[1]->IsFoldable())
        return;
      duckdb::vector<ExprPtr> children;
      children.push_back(argument->Copy());
      children.push_back(round.GetChildren()[1]->Copy());
      duckdb::FunctionBinder binder(context_);
      argument= binder.BindScalarFunction(
          duckdb::Identifier(DEFAULT_SCHEMA),
          duckdb::Identifier(MARIADB_ROUNDED_TEXT), std::move(children));
    };
    if (expression->GetExpressionClass() !=
        duckdb::ExpressionClass::BOUND_FUNCTION)
      return;
    auto &function= expression->Cast<duckdb::BoundFunctionExpression>();
    if (duckdb::BoundCastExpression::IsCast(*expression))
    {
      if (expression->GetReturnType().id() != duckdb::LogicalTypeId::VARCHAR)
        return;
      auto &child= duckdb::BoundCastExpression::ChildMutable(function);
      print(child);
      if (child->GetReturnType().id() == duckdb::LogicalTypeId::VARCHAR)
      {
        auto text= std::move(child);
        expression= std::move(text);
      }
      return;
    }
    const auto &name= function.Function().GetName();
    if (collations_ && name == duckdb::Identifier("concat") &&
        date_in_text(*expression) &&
        function.GetChildren()[0]->GetReturnType() == expression->GetReturnType())
    {
      auto text= std::move(function.GetChildrenMutable()[0]);
      text->SetAlias(expression->GetAlias());
      expression= std::move(text);
      return;
    }
    if (name == duckdb::Identifier("concat") ||
        name == duckdb::Identifier("concat_ws"))
      for (auto &child : function.GetChildrenMutable())
        print(child);
  }

  /* REGEXP follows the collation */
  /* 'a$' finds 'a' and a newline at the end, too */
  bool match_final_newline(ExprPtr &pattern)
  {
    std::string text, changed;
    if (!get_constant(*pattern, text) || text.find('$') == std::string::npos ||
        text.find("(?m") != std::string::npos)
      return false;
    bool in_class= false;
    for (size_t i= 0; i < text.size(); i++)
    {
      if (text[i] == '\\' && i + 1 < text.size())
      {
        changed+= text.substr(i++, 2);
        continue;
      }
      in_class= in_class ? text[i] != ']' : text[i] == '[';
      changed+= text[i] == '$' && !in_class ? "(?:\\n?$)"
                                            : std::string(1, text[i]);
    }
    pattern= literal(changed);
    return true;
  }

  void rebind_regexp(ExprPtr &expression, bool any_case)
  {
    const std::string name=
        expression->Cast<duckdb::BoundFunctionExpression>()
            .Function()
            .GetName()
            .GetIdentifierName();
    expression= call(name.c_str(), std::move(arguments_of(expression)));
    if (name != "regexp_matches")
      expression->Cast<duckdb::BoundFunctionExpression>()
          .BindInfoMutable()
          ->Cast<duckdb::RegexpBaseBindData>()
          .options.set_case_sensitive(!any_case);
  }

  void rewrite_regexp(ExprPtr &expression)
  {
    if (expression->GetExpressionClass() !=
        duckdb::ExpressionClass::BOUND_FUNCTION)
      return;
    auto &function= expression->Cast<duckdb::BoundFunctionExpression>();
    const auto &name= function.Function().GetName();
    const bool is_condition= name == duckdb::Identifier("regexp_matches");
    if (!collations_ || function.GetChildren().size() < 2 ||
        (is_condition ? function.GetChildren().size() != 2
                      : name != duckdb::Identifier("regexp_instr") &&
                            name != duckdb::Identifier("regexp_substr") &&
                            name != duckdb::Identifier("regexp_replace")))
      return;
    const bool any_case=
        !(collation_of({&function.GetChildrenMutable()[0],
                        &function.GetChildrenMutable()[1]})
              ->state &
          (MY_CS_BINSORT | MY_CS_CSSORT));
    if (!is_condition)
      function.BindInfoMutable()
          ->Cast<duckdb::RegexpBaseBindData>()
          .options.set_case_sensitive(!any_case);
    if (!is_condition && name != duckdb::Identifier("regexp_instr"))
      return;
    const bool has_end=
        match_final_newline(function.GetChildrenMutable()[1]);
    if (!is_condition)
    {
      if (has_end)
        rebind_regexp(expression, any_case);
      return;
    }
    if (!any_case)
    {
      if (has_end)
        rebind_regexp(expression, false);
      return;
    }
    duckdb::vector<ExprPtr> children;
    for (auto &child : function.GetChildrenMutable())
      children.push_back(std::move(child));
    children.push_back(duckdb::make_uniq<duckdb::BoundConstantExpression>(
        duckdb::Value("i")));
    duckdb::FunctionBinder binder(context_);
    expression= binder.BindScalarFunction(
        duckdb::Identifier(DEFAULT_SCHEMA),
        duckdb::Identifier("regexp_matches"), std::move(children));
  }

  /* At the end, because the collation of CAST(x AS CHAR) depends on it */
  static void remove_cast_markers(duckdb::LogicalOperator &op)
  {
    duckdb::LogicalOperatorVisitor::EnumerateExpressions(
        op, [](ExprPtr *expression) { remove_cast_marker(*expression); });
    for (auto &child : op.children)
      remove_cast_markers(*child);
  }

  static void remove_cast_marker(ExprPtr &expression)
  {
    duckdb::ExpressionIterator::EnumerateChildren(
        *expression, [](ExprPtr &child) { remove_cast_marker(child); });
    if (expression->GetExpressionClass() !=
        duckdb::ExpressionClass::BOUND_FUNCTION)
      return;
    auto &function= expression->Cast<duckdb::BoundFunctionExpression>();
    if (function.Function().GetName() != duckdb::Identifier(MARIADB_CAST_MARKER))
      return;
    auto child= std::move(function.GetChildrenMutable()[0]);
    child->SetAlias(expression->GetAlias());
    expression= std::move(child);
  }

  /* WHERE text */
  void rewrite_condition(ExprPtr &expression)
  {
    if (expression->GetReturnType().id() == duckdb::LogicalTypeId::BOOLEAN &&
        is_text_as_number(*expression))
      expression= duckdb::BoundComparisonExpression::Create(
          duckdb::ExpressionType::COMPARE_NOTEQUAL,
          column_to_double(std::move(expression)),
          duckdb::make_uniq<duckdb::BoundConstantExpression>(
              duckdb::Value::DOUBLE(0)));
  }

  void rewrite_text_comparison(ExprPtr &expression)
  {
    auto &expr= *expression;
    const auto type= expr.GetExpressionType();
    if (expr.GetExpressionClass() == duckdb::ExpressionClass::BOUND_OPERATOR &&
        (type == duckdb::ExpressionType::COMPARE_IN ||
         type == duckdb::ExpressionType::COMPARE_NOT_IN))
    {
      std::vector<ExprPtr *> operands;
      for (auto &child :
           expr.Cast<duckdb::BoundOperatorExpression>().GetChildrenMutable())
        operands.push_back(&child);
      compare_as_double(operands);
      return;
    }
    if (expr.GetExpressionClass() != duckdb::ExpressionClass::BOUND_FUNCTION)
      return;
    auto &func= expr.Cast<duckdb::BoundFunctionExpression>();
    if (duckdb::BoundComparisonExpression::IsComparison(expr))
    {
      auto &left= duckdb::BoundComparisonExpression::LeftMutable(func);
      auto &right= duckdb::BoundComparisonExpression::RightMutable(func);
      /* text IS TRUE */
      if (type == duckdb::ExpressionType::COMPARE_DISTINCT_FROM ||
          type == duckdb::ExpressionType::COMPARE_NOT_DISTINCT_FROM)
        return;
      if (compare_as_double({&left, &right}))
        expression= duckdb::BoundComparisonExpression::Create(
            type, std::move(left), std::move(right));
    }
    else if (type == duckdb::ExpressionType::COMPARE_BETWEEN)
    {
      auto &input= duckdb::BoundBetweenExpression::InputMutable(func);
      auto &lower= duckdb::BoundBetweenExpression::LowerBoundMutable(func);
      auto &upper= duckdb::BoundBetweenExpression::UpperBoundMutable(func);
      const bool from= duckdb::BoundBetweenExpression::LowerInclusive(func);
      const bool to= duckdb::BoundBetweenExpression::UpperInclusive(func);
      if (compare_as_double({&input, &lower, &upper}))
        expression= duckdb::BoundBetweenExpression::Create(
            std::move(input), std::move(lower), std::move(upper), from, to);
    }
  }

  void rewrite_collated_comparison(ExprPtr &expression)
  {
    if (!collations_)
      return;
    auto &expr= *expression;
    const auto type= expr.GetExpressionType();
    if (expr.GetExpressionClass() == duckdb::ExpressionClass::BOUND_OPERATOR &&
        (type == duckdb::ExpressionType::COMPARE_IN ||
         type == duckdb::ExpressionType::COMPARE_NOT_IN))
    {
      std::vector<ExprPtr *> operands;
      for (auto &child :
           expr.Cast<duckdb::BoundOperatorExpression>().GetChildrenMutable())
        operands.push_back(&child);
      if (is_text(**operands[0]) &&
          std::all_of(operands.begin() + 1, operands.end(),
                      [](const ExprPtr *value) {
                        return (*value)->IsFoldable();
                      }))
      {
        Collation collation= collation_of(operands);
        if (type == duckdb::ExpressionType::COMPARE_IN &&
            compares_bytes(collation) && !(collation->state & MY_CS_NOPAD) &&
            padded_lookup(expression, operands))
          return;
        if (has_text_key(*operands[0], collation))
        {
          for (auto *operand : operands)
            *operand= text_key(context_, **operand, collation);
          return;
        }
      }
      compare_texts(operands, false);
      return;
    }
    if (expr.GetExpressionClass() != duckdb::ExpressionClass::BOUND_FUNCTION)
      return;
    auto &func= expr.Cast<duckdb::BoundFunctionExpression>();
    if (duckdb::BoundComparisonExpression::IsComparison(expr))
    {
      auto &left= duckdb::BoundComparisonExpression::LeftMutable(func);
      auto &right= duckdb::BoundComparisonExpression::RightMutable(func);
      if (is_text(*left) &&
          !compare_with_index(expression, left, right,
                              collation_of({&left, &right})))
      {
        compare_texts({&left, &right}, is_range(type));
        expression= duckdb::BoundComparisonExpression::Create(
            type, std::move(left), std::move(right));
      }
    }
    else if (type == duckdb::ExpressionType::COMPARE_BETWEEN)
    {
      auto &input= duckdb::BoundBetweenExpression::InputMutable(func);
      auto &lower= duckdb::BoundBetweenExpression::LowerBoundMutable(func);
      auto &upper= duckdb::BoundBetweenExpression::UpperBoundMutable(func);
      if (compare_texts({&input, &lower, &upper}, true))
        expression= duckdb::BoundBetweenExpression::Create(
            std::move(input), std::move(lower), std::move(upper),
            duckdb::BoundBetweenExpression::LowerInclusive(func),
            duckdb::BoundBetweenExpression::UpperInclusive(func));
    }
  }

  /* If any operand is a cast to TIMESTAMPTZ from local time, compare all
     operands as naive TIMESTAMP. */
  void compare_as_local(const std::vector<ExprPtr *> &operands)
  {
    bool local= false;
    for (auto *op : operands)
      local|= is_local_to_tz_cast(**op);
    if (!local)
      return;
    for (auto *op : operands)
    {
      auto &expr= **op;
      if (expr.GetReturnType().id() != duckdb::LogicalTypeId::TIMESTAMP_TZ)
        continue;
      int64_t unused;
      if (is_local_to_tz_cast(expr) &&
          constant_local_time(expr, &unused) != ConstLocal::INSTANT)
      {
        /* Drop the cast to TIMESTAMPTZ, cast its source to TIMESTAMP */
        auto &cast= expr.Cast<duckdb::BoundFunctionExpression>();
        bool try_cast= duckdb::BoundCastExpression::IsTryCast(cast);
        auto child=
            std::move(duckdb::BoundCastExpression::ChildMutable(cast));
        *op= duckdb::BoundCastExpression::AddCastToType(
            context_, std::move(child), LogicalType::TIMESTAMP, try_cast);
      }
      else
        /* An instant, including a string with an offset: its local time */
        *op= duckdb::BoundCastExpression::AddCastToType(
            context_, std::move(*op), LogicalType::TIMESTAMP);
    }
  }

  /* The instant side of a comparison that can be expanded against a
     constant: TIMESTAMPTZ, not itself a local-time cast, not volatile */
  static bool is_instant_operand(const duckdb::Expression &expr)
  {
    return expr.GetReturnType().id() == duckdb::LogicalTypeId::TIMESTAMP_TZ &&
           !is_local_to_tz_cast(expr) && !expr.IsVolatile();
  }

  enum class ConstLocal
  {
    LOCAL,   /* a local time: *local_us is set */
    INSTANT, /* a string with an offset or zone: compare as instant */
    OTHER    /* not a usable constant */
  };

  /* The local time of a cast whose source is a constant */
  ConstLocal constant_local_time(const duckdb::Expression &cast,
                                 int64_t *local_us)
  {
    auto &child= cast_child(cast);
    if (!child.IsFoldable())
      return ConstLocal::OTHER;
    duckdb::Value value;
    if (!duckdb::ExpressionExecutor::TryEvaluateScalar(context_, child,
                                                        value) ||
        value.IsNull())
      return ConstLocal::OTHER;
    duckdb::timestamp_t ts;
    switch (value.type().id())
    {
    case duckdb::LogicalTypeId::TIMESTAMP:
      ts= value.GetValue<duckdb::timestamp_t>();
      break;
    case duckdb::LogicalTypeId::DATE:
      if (!duckdb::TryCast::Operation(value.GetValue<duckdb::date_t>(), ts,
                                      false))
        return ConstLocal::OTHER;
      break;
    case duckdb::LogicalTypeId::VARCHAR: {
      auto str= value.ToString();
      duckdb::string_t tz(nullptr, 0);
      bool has_offset= false;
      if (duckdb::Timestamp::TryConvertTimestampTZ(str.c_str(), str.size(),
                                                   ts, true, has_offset,
                                                   tz) !=
          duckdb::TimestampCastResult::SUCCESS)
        return ConstLocal::OTHER;
      if (has_offset || tz.GetSize())
        return ConstLocal::INSTANT;
      break;
    }
    default:
      return ConstLocal::OTHER;
    }
    if (!ts.IsFinite())
      return ConstLocal::INSTANT;
    *local_us= ts.value;
    return ConstLocal::LOCAL;
  }

  ExprPtr instant_constant(int64_t us)
  {
    return duckdb::make_uniq<duckdb::BoundConstantExpression>(
        duckdb::Value::TIMESTAMPTZ(duckdb::timestamp_tz_t(us)));
  }

  ExprPtr compare(duckdb::ExpressionType type, const duckdb::Expression &x,
                  int64_t us)
  {
    return duckdb::BoundComparisonExpression::Create(type, x.Copy(),
                                                     instant_constant(us));
  }

  static ExprPtr conj(duckdb::ExpressionType type, ExprPtr a, ExprPtr b)
  {
    duckdb::vector<ExprPtr> children;
    children.push_back(std::move(a));
    children.push_back(std::move(b));
    return duckdb::BoundConjunctionExpression::Create(type, std::move(children));
  }

  /* "local time of x <op> L" as a condition on x's instants */
  ExprPtr expand(duckdb::ExpressionType op, const duckdb::Expression &x,
                 int64_t local_us)
  {
    using duckdb::ExpressionType;
    const auto AND= ExpressionType::CONJUNCTION_AND;
    const auto OR= ExpressionType::CONJUNCTION_OR;
    auto in= local_time_instants(*zone_, local_us);
    switch (in.kind)
    {
    case LocalTimeInstants::SINGLE:
      return compare(op, x, in.i1);
    case LocalTimeInstants::SKIPPED:
      switch (op)
      {
      case ExpressionType::COMPARE_EQUAL: /* never; NULL stays NULL */
        return conj(AND, compare(ExpressionType::COMPARE_EQUAL, x, in.t),
                    compare(ExpressionType::COMPARE_NOTEQUAL, x, in.t));
      case ExpressionType::COMPARE_NOTEQUAL:
        return conj(OR, compare(ExpressionType::COMPARE_EQUAL, x, in.t),
                    compare(ExpressionType::COMPARE_NOTEQUAL, x, in.t));
      case ExpressionType::COMPARE_LESSTHAN:
      case ExpressionType::COMPARE_LESSTHANOREQUALTO:
        return compare(ExpressionType::COMPARE_LESSTHAN, x, in.t);
      default:
        return compare(ExpressionType::COMPARE_GREATERTHANOREQUALTO, x, in.t);
      }
    case LocalTimeInstants::REPEATED:
      /* Instants [t0, t) show local times [A, B), then [t, t2) show them
         again; i1 and i2 are L's two instants. */
      switch (op)
      {
      case ExpressionType::COMPARE_EQUAL:
        return conj(OR, compare(op, x, in.i1), compare(op, x, in.i2));
      case ExpressionType::COMPARE_NOTEQUAL:
        return conj(AND, compare(op, x, in.i1), compare(op, x, in.i2));
      case ExpressionType::COMPARE_LESSTHAN:
      case ExpressionType::COMPARE_LESSTHANOREQUALTO:
        return conj(
            OR, compare(op, x, in.i1),
            conj(AND,
                 compare(ExpressionType::COMPARE_GREATERTHANOREQUALTO, x, in.t),
                 compare(op, x, in.i2)));
      default: /* > and >= */
        return conj(
            OR,
            conj(AND, compare(op, x, in.i1),
                 compare(ExpressionType::COMPARE_LESSTHAN, x, in.t)),
            compare(op, x, in.i2));
      }
    }
    return nullptr;
  }

  static bool is_ordered_comparison(duckdb::ExpressionType type)
  {
    switch (type)
    {
    case duckdb::ExpressionType::COMPARE_EQUAL:
    case duckdb::ExpressionType::COMPARE_NOTEQUAL:
    case duckdb::ExpressionType::COMPARE_LESSTHAN:
    case duckdb::ExpressionType::COMPARE_LESSTHANOREQUALTO:
    case duckdb::ExpressionType::COMPARE_GREATERTHAN:
    case duckdb::ExpressionType::COMPARE_GREATERTHANOREQUALTO:
      return true;
    default:
      return false;
    }
  }

  /* x <op> cast(constant) on instants; nullptr if it does not apply.
     *instant is set when the constant is itself an instant. */
  ExprPtr try_expand(duckdb::ExpressionType op, const duckdb::Expression &x,
                     const duckdb::Expression &cast, bool *instant)
  {
    *instant= false;
    if (!is_ordered_comparison(op) || !is_instant_operand(x))
      return nullptr;
    int64_t local_us;
    switch (constant_local_time(cast, &local_us))
    {
    case ConstLocal::LOCAL:
      return expand(op, x, local_us);
    case ConstLocal::INSTANT:
      *instant= true;
      return nullptr;
    case ConstLocal::OTHER:
      return nullptr;
    }
    return nullptr;
  }

  /*
    A string that is compared with a DATE and has a time of day. DuckDB casts
    it to DATE, MariaDB compares both as DATETIME.
  */
  bool is_date_with_time(const duckdb::Expression &expr,
                         duckdb::timestamp_t &value)
  {
    if (expr.GetExpressionClass() != duckdb::ExpressionClass::BOUND_FUNCTION ||
        !duckdb::BoundCastExpression::IsCast(expr))
      return false;
    auto &cast= expr.Cast<duckdb::BoundFunctionExpression>();
    if (duckdb::BoundCastExpression::TargetType(cast).id() !=
            duckdb::LogicalTypeId::DATE ||
        duckdb::BoundCastExpression::SourceType(cast).id() !=
            duckdb::LogicalTypeId::VARCHAR ||
        !cast_child(cast).IsFoldable())
      return false;
    duckdb::Value text;
    if (!duckdb::ExpressionExecutor::TryEvaluateScalar(
            context_, cast_child(cast), text) ||
        text.IsNull())
      return false;
    const std::string str= text.ToString();
    return duckdb::Timestamp::TryConvertTimestamp(str.c_str(), str.size(),
                                                  value, false) ==
               duckdb::TimestampCastResult::SUCCESS &&
           value.IsFinite() && duckdb::Timestamp::GetTime(value).value != 0;
  }

  ExprPtr date_as_datetime(ExprPtr expression)
  {
    duckdb::timestamp_t value;
    if (is_date_with_time(*expression, value))
      return duckdb::make_uniq<duckdb::BoundConstantExpression>(
          duckdb::Value::TIMESTAMP(value));
    return duckdb::BoundCastExpression::AddCastToType(
        context_, std::move(expression), LogicalType::TIMESTAMP);
  }

  /* x <op> a day at some time; the days before and after it stay a range */
  ExprPtr compare_date(duckdb::ExpressionType op, ExprPtr x, ExprPtr day)
  {
    using duckdb::ExpressionType;
    switch (op)
    {
    case ExpressionType::COMPARE_LESSTHAN:
    case ExpressionType::COMPARE_LESSTHANOREQUALTO:
      op= ExpressionType::COMPARE_LESSTHANOREQUALTO;
      break;
    case ExpressionType::COMPARE_GREATERTHAN:
    case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
      op= ExpressionType::COMPARE_GREATERTHAN;
      break;
    default:
      x= date_as_datetime(std::move(x));
      day= date_as_datetime(std::move(day));
    }
    return duckdb::BoundComparisonExpression::Create(op, std::move(x),
                                                     std::move(day));
  }

  void rewrite_date_comparison(ExprPtr &expression)
  {
    auto &expr= *expression;
    const auto type= expr.GetExpressionType();
    duckdb::timestamp_t value;
    if (expr.GetExpressionClass() == duckdb::ExpressionClass::BOUND_OPERATOR &&
        (type == duckdb::ExpressionType::COMPARE_IN ||
         type == duckdb::ExpressionType::COMPARE_NOT_IN))
    {
      auto &children=
          expr.Cast<duckdb::BoundOperatorExpression>().GetChildrenMutable();
      bool found= false;
      for (auto &child : children)
        found|= is_date_with_time(*child, value);
      if (found)
        for (auto &child : children)
          child= date_as_datetime(std::move(child));
      return;
    }
    if (expr.GetExpressionClass() != duckdb::ExpressionClass::BOUND_FUNCTION)
      return;
    auto &func= expr.Cast<duckdb::BoundFunctionExpression>();
    if (duckdb::BoundComparisonExpression::IsComparison(expr))
    {
      auto &left= duckdb::BoundComparisonExpression::LeftMutable(func);
      auto &right= duckdb::BoundComparisonExpression::RightMutable(func);
      if (is_date_with_time(*right, value))
        expression= compare_date(type, std::move(left), std::move(right));
      else if (is_date_with_time(*left, value))
        expression= compare_date(duckdb::FlipComparisonExpression(type),
                                 std::move(right), std::move(left));
      return;
    }
    if (type != duckdb::ExpressionType::COMPARE_BETWEEN)
      return;
    auto &input= duckdb::BoundBetweenExpression::InputMutable(func);
    auto &lower= duckdb::BoundBetweenExpression::LowerBoundMutable(func);
    auto &upper= duckdb::BoundBetweenExpression::UpperBoundMutable(func);
    if (input->IsVolatile() || (!is_date_with_time(*lower, value) &&
                                !is_date_with_time(*upper, value)))
      return;
    auto from= duckdb::BoundComparisonExpression::Create(
        duckdb::BoundBetweenExpression::LowerComparisonType(
            duckdb::BoundBetweenExpression::LowerInclusive(func)),
        input->Copy(), std::move(lower));
    auto to= duckdb::BoundComparisonExpression::Create(
        duckdb::BoundBetweenExpression::UpperComparisonType(
            duckdb::BoundBetweenExpression::UpperInclusive(func)),
        std::move(input), std::move(upper));
    rewrite_date_comparison(from);
    rewrite_date_comparison(to);
    expression= conj(duckdb::ExpressionType::CONJUNCTION_AND, std::move(from),
                     std::move(to));
  }

  /* MariaDB rounds DECIMALs to the digits it shows: p/3*3 = p */
  void compare_shown(const std::vector<ExprPtr *> &operands)
  {
    auto uncast= [](const ExprPtr &operand) -> const duckdb::Expression & {
      return duckdb::BoundCastExpression::IsCast(*operand)
                 ? cast_child(*operand)
                 : *operand;
    };
    for (const auto *operand : operands)
    {
      const auto &type= uncast(*operand).GetReturnType();
      if (!type.IsNumeric() || reals_->is_real(uncast(*operand), *op_))
        return;
    }
    bool changed= false, decimals= true;
    std::vector<ExprPtr> numbers;
    LogicalType common;
    for (const auto *operand : operands)
    {
      const auto &number= uncast(*operand);
      const int shown= digits_->digits(number, *op_);
      const bool hides= hides_digits(number.GetReturnType(), shown);
      numbers.push_back(hides ? rounded(number, shown) : number.Copy());
      changed|= hides;
      const LogicalType type= numbers.back()->GetReturnType();
      decimals&= type.id() == duckdb::LogicalTypeId::DECIMAL ||
                 type.IsIntegral();
      common= numbers.size() == 1
                  ? type
                  : LogicalType::MaxLogicalType(context_, common, type);
    }
    if (!changed)
      return;
    if (!decimals)
      common= LogicalType::DOUBLE;
    for (size_t i= 0; i < operands.size(); i++)
      *operands[i]= duckdb::BoundCastExpression::AddCastToType(
          context_, std::move(numbers[i]), common);
  }

  static bool hides_digits(const LogicalType &type, int shown)
  {
    return shown != UNKNOWN_DIGITS &&
           (type.id() == duckdb::LogicalTypeId::DOUBLE ||
            (type.id() == duckdb::LogicalTypeId::DECIMAL &&
             shown < duckdb::DecimalType::GetScale(type)));
  }

  ExprPtr rounded(const duckdb::Expression &number, int digits)
  {
    duckdb::vector<ExprPtr> arguments;
    if (number.GetExpressionClass() ==
            duckdb::ExpressionClass::BOUND_FUNCTION &&
        number.Cast<duckdb::BoundFunctionExpression>().Function().GetName() ==
            duckdb::Identifier(MARIADB_QUOTIENT))
    {
      for (const auto &argument :
           number.Cast<duckdb::BoundFunctionExpression>().GetChildren())
        arguments.push_back(duckdb::BoundCastExpression::IsCast(*argument)
                                ? cast_child(*argument).Copy()
                                : argument->Copy());
      return call(MARIADB_EXACT_QUOTIENT, std::move(arguments));
    }
    arguments.push_back(number.Copy());
    arguments.push_back(duckdb::make_uniq<duckdb::BoundConstantExpression>(
        duckdb::Value::INTEGER(digits)));
    return call("round", std::move(arguments));
  }

  /* The columns of a UNION have as many digits as the longest part shows */
  void unite_shown(duckdb::LogicalOperator &op)
  {
    for (const auto &child : op.children)
      if (child->type != duckdb::LogicalOperatorType::LOGICAL_PROJECTION)
        return;
    for (size_t i= 0; i < op.children[0]->expressions.size(); i++)
    {
      int digits= 0;
      for (const auto &child : op.children)
        digits= std::max(digits,
                         digits_->digits(*child->expressions[i], *child));
      for (auto &child : op.children)
      {
        auto &value= child->expressions[i];
        const LogicalType type= value->GetReturnType();
        if (!hides_digits(type, digits) || reals_->is_real(*value, *child))
          continue;
        const auto alias= value->GetAlias();
        value= duckdb::BoundCastExpression::AddCastToType(
            context_, rounded(*value, digits), type);
        value->SetAlias(alias);
      }
    }
  }

  static ExprPtr column_of(duckdb::LogicalOperator &source, size_t position)
  {
    return duckdb::make_uniq<duckdb::BoundColumnRefExpression>(
        source.types[position], source.GetColumnBindings()[position]);
  }

  void reduce_intersect(duckdb::LogicalSetOperation &op)
  {
    if (!largest_ || op.setop_all || op.children.size() != 2)
      return;
    auto &right= op.children[1];
    if (right->type != duckdb::LogicalOperatorType::LOGICAL_PROJECTION ||
        right->expressions.size() != 1)
      return;
    const auto &value= *right->expressions[0];
    if (value.GetExpressionClass() != duckdb::ExpressionClass::BOUND_COLUMN_REF ||
        !value.GetReturnType().IsIntegral() ||
        !(largest_->of(value, *right) < STANDARD_VECTOR_SIZE / 2) ||
        right->EstimateCardinality(context_) <= STANDARD_VECTOR_SIZE)
      return;
    right->ResolveOperatorTypes();
    duckdb::vector<ExprPtr> target;
    target.push_back(column_of(*right, 0));
    auto keys= duckdb::make_uniq<duckdb::LogicalDistinct>(
        std::move(target), duckdb::DistinctType::DISTINCT);
    keys->children.push_back(std::move(right));
    keys->ResolveOperatorTypes();
    right= std::move(keys);
  }

  /* EXCEPT and INTERSECT of text need the collations, see join_text_sets() */
  void note_text_set(duckdb::LogicalOperator &op)
  {
    if (!collations_)
      return;
    op.ResolveOperatorTypes();
    if (std::none_of(op.types.begin(), op.types.end(),
                     [](const LogicalType &type) {
                       return type.id() == duckdb::LogicalTypeId::VARCHAR;
                     }))
      return;
    auto &collations= text_sets_[&op];
    for (size_t i= 0; i < op.types.size(); i++)
    {
      const auto left= column_of(*op.children[0], i),
                 right= column_of(*op.children[1], i);
      collations.push_back(
          collations_->common({left.get(), right.get()}, op));
    }
  }

  /**
    Adds the keys of the columns, so that each is calculated once
    @return the position of the key of each column
  */
  std::vector<size_t> add_keys(duckdb::unique_ptr<duckdb::LogicalOperator> &rows,
                               const std::vector<Collation> &collations,
                               duckdb::Binder &binder)
  {
    std::vector<size_t> positions;
    duckdb::vector<ExprPtr> columns, keys;
    for (size_t i= 0; i < collations.size(); i++)
    {
      columns.push_back(column_of(*rows, i));
      auto key= columns.back()->Copy();
      use_key(key, collations[i]);
      const bool is_column=
          key->GetExpressionClass() == duckdb::ExpressionClass::BOUND_COLUMN_REF;
      positions.push_back(is_column ? i : collations.size() + keys.size());
      if (!is_column)
        keys.push_back(std::move(key));
    }
    for (auto &key : keys)
      columns.push_back(std::move(key));
    auto projection= duckdb::make_uniq<duckdb::LogicalProjection>(
        binder.GenerateTableIndex(), std::move(columns));
    projection->children.push_back(std::move(rows));
    projection->ResolveOperatorTypes();
    rows= std::move(projection);
    return positions;
  }

  /* Adds ROW_NUMBER() OVER (PARTITION BY the keys) */
  void number_equal_rows(duckdb::unique_ptr<duckdb::LogicalOperator> &rows,
                         const std::vector<size_t> &keys,
                         duckdb::Binder &binder)
  {
    auto number=
        duckdb::GetBuiltinWindowFunction(context_, "row_number", {})
            ->Bind(context_);
    number->WindowStartMutable()= duckdb::WindowBoundary::UNBOUNDED_PRECEDING;
    number->WindowEndMutable()= duckdb::WindowBoundary::CURRENT_ROW_ROWS;
    for (const size_t key : keys)
      number->PartitionsMutable().push_back(column_of(*rows, key));
    auto window= duckdb::make_uniq<duckdb::LogicalWindow>(
        binder.GenerateTableIndex());
    window->expressions.push_back(std::move(number));
    window->children.push_back(std::move(rows));
    window->ResolveOperatorTypes();
    rows= std::move(window);
  }

public:
  /*
    DuckDB compares the text itself in EXCEPT and INTERSECT. It runs them as the
    joins that these become here, with the keys of MariaDB.
  */
  void join_text_sets(duckdb::unique_ptr<duckdb::LogicalOperator> &op,
                      duckdb::Binder &binder)
  {
    /* DuckDB drops equal rows after the set operation, which happens here */
    const bool drops_equal=
        op->type == duckdb::LogicalOperatorType::LOGICAL_DISTINCT &&
        op->Cast<duckdb::LogicalDistinct>().distinct_type ==
            duckdb::DistinctType::DISTINCT &&
        text_sets_.count(op->children[0].get()) &&
        !op->children[0]->Cast<duckdb::LogicalSetOperation>().setop_all;
    for (auto &child : op->children)
      join_text_sets(child, binder);
    if (drops_equal)
    {
      auto rows= std::move(op->children[0]);
      op= std::move(rows);
      return;
    }
    if (collations_ &&
        op->type == duckdb::LogicalOperatorType::LOGICAL_COMPARISON_JOIN)
      padded_join(op->Cast<duckdb::LogicalComparisonJoin>(), binder);
    if (op->type == duckdb::LogicalOperatorType::LOGICAL_INTERSECT)
      reduce_intersect(op->Cast<duckdb::LogicalSetOperation>());
    const auto set= text_sets_.find(op.get());
    if (set == text_sets_.end())
      return;
    auto join= duckdb::make_uniq<duckdb::LogicalComparisonJoin>(
        op->type == duckdb::LogicalOperatorType::LOGICAL_EXCEPT
            ? duckdb::JoinType::ANTI
            : duckdb::JoinType::SEMI);
    join->children= std::move(op->children);
    for (auto &child : join->children)
      child->ResolveOperatorTypes();
    /* INTERSECT ALL: the second 'a' matches only a second one on the other side */
    const bool is_all= op->Cast<duckdb::LogicalSetOperation>().setop_all;
    std::vector<std::vector<size_t>> positions;
    for (auto &child : join->children)
    {
      positions.push_back(add_keys(child, set->second, binder));
      if (is_all)
        number_equal_rows(child, positions.back(), binder);
    }
    duckdb::vector<ExprPtr> keys, columns;
    for (size_t i= 0; i < set->second.size(); i++)
    {
      auto left= column_of(*join->children[0], positions[0][i]),
           right= column_of(*join->children[1], positions[1][i]);
      columns.push_back(column_of(*join->children[0], i));
      keys.push_back(left->Copy());
      join->conditions.emplace_back(
          std::move(left), std::move(right),
          duckdb::ExpressionType::COMPARE_NOT_DISTINCT_FROM);
    }
    duckdb::unique_ptr<duckdb::LogicalOperator> rows;
    if (is_all)
    {
      auto number_of= [](duckdb::LogicalOperator &child) {
        return column_of(child, child.types.size() - 1);
      };
      join->conditions.emplace_back(
          number_of(*join->children[0]), number_of(*join->children[1]),
          duckdb::ExpressionType::COMPARE_EQUAL);
      rows= std::move(join);
    }
    else
    {
      rows= duckdb::make_uniq<duckdb::LogicalDistinct>(
          std::move(keys), duckdb::DistinctType::DISTINCT);
      rows->children.push_back(std::move(join));
    }
    auto result= duckdb::make_uniq<duckdb::LogicalProjection>(
        op->Cast<duckdb::LogicalSetOperation>().table_index,
        std::move(columns));
    result->children.push_back(std::move(rows));
    result->ResolveOperatorTypes();
    op= std::move(result);
  }

private:
  /*
    a.id = b.id + 1: a sum of INT columns is a BIGINT, and then DuckDB does not see
    that a.id < 100 is a condition for b, too. If no sum in the tables is that
    large, both are an INT.
  */
  void compare_as_int(ExprPtr &left, ExprPtr &right)
  {
    if (!largest_ || (!is_sum(*left) && !is_sum(*right)))
      return;
    auto a= as_int(*left), b= as_int(*right);
    if (!a || !b)
      return;
    left= std::move(a);
    right= std::move(b);
  }

  static bool is_sum(const duckdb::Expression &expression)
  {
    if (expression.GetReturnType().id() != duckdb::LogicalTypeId::BIGINT ||
        expression.GetExpressionClass() !=
            duckdb::ExpressionClass::BOUND_FUNCTION)
      return false;
    const auto &function= expression.Cast<duckdb::BoundFunctionExpression>();
    return function.GetChildren().size() == 2 &&
           (function.Function().GetName() == duckdb::Identifier("+") ||
            function.Function().GetName() == duckdb::Identifier("-"));
  }

  ExprPtr as_int(const duckdb::Expression &expression)
  {
    const auto INT= duckdb::LogicalTypeId::INTEGER;
    if (expression.GetExpressionClass() ==
        duckdb::ExpressionClass::BOUND_CONSTANT)
    {
      const auto number=
          expression.Cast<duckdb::BoundConstantExpression>().GetValue();
      auto value= number.DefaultTryCastAs(LogicalType::INTEGER);
      return !number.IsNull() && number.type().IsIntegral() && value
                 ? duckdb::make_uniq<duckdb::BoundConstantExpression>(*value)
                 : nullptr;
    }
    if (duckdb::BoundCastExpression::IsCast(expression))
    {
      const auto &child= cast_child(expression);
      return child.GetReturnType().id() == INT ? child.Copy() : as_int(child);
    }
    if (!is_sum(expression) || !(largest_->of(expression, *op_) < 2147483647.0))
      return nullptr;
    const auto &function= expression.Cast<duckdb::BoundFunctionExpression>();
    duckdb::vector<ExprPtr> parts;
    for (const auto &child : function.GetChildren())
    {
      parts.push_back(as_int(*child));
      if (!parts.back())
        return nullptr;
    }
    return call(function.Function().GetName() == duckdb::Identifier("+")
                    ? "duckdb_native_add"
                    : "duckdb_native_subtract",
                std::move(parts));
  }

  void rewrite_shown_comparison(ExprPtr &expression)
  {
    const auto type= expression->GetExpressionType();
    if (duckdb::BoundComparisonExpression::IsComparison(*expression))
    {
      auto &comparison= expression->Cast<duckdb::BoundFunctionExpression>();
      compare_shown({&duckdb::BoundComparisonExpression::LeftMutable(comparison),
                     &duckdb::BoundComparisonExpression::RightMutable(
                         comparison)});
    }
    else if (expression->GetExpressionClass() ==
                 duckdb::ExpressionClass::BOUND_OPERATOR &&
             (type == duckdb::ExpressionType::COMPARE_IN ||
              type == duckdb::ExpressionType::COMPARE_NOT_IN))
    {
      /* A list of more than one it takes as they are */
      auto &children=
          expression->Cast<duckdb::BoundOperatorExpression>()
              .GetChildrenMutable();
      if (children.size() == 2)
        compare_shown({&children[0], &children[1]});
    }
  }

  void rewrite_comparison(ExprPtr &expression)
  {
    rewrite_date_comparison(expression);
    rewrite_text_comparison(expression);
    rewrite_shown_comparison(expression);
    auto &expr= *expression;
    auto type= expr.GetExpressionType();

    if (expr.GetExpressionClass() == duckdb::ExpressionClass::BOUND_OPERATOR &&
        (type == duckdb::ExpressionType::COMPARE_IN ||
         type == duckdb::ExpressionType::COMPARE_NOT_IN))
    {
      rewrite_in(expression);
      return;
    }
    if (expr.GetExpressionClass() != duckdb::ExpressionClass::BOUND_FUNCTION)
      return;
    auto &func= expr.Cast<duckdb::BoundFunctionExpression>();

    if (duckdb::BoundComparisonExpression::IsComparison(expr))
    {
      auto &left= duckdb::BoundComparisonExpression::LeftMutable(func);
      auto &right= duckdb::BoundComparisonExpression::RightMutable(func);
      bool lcast= is_local_to_tz_cast(*left), rcast= is_local_to_tz_cast(*right);
      if (!lcast && !rcast)
        return;
      if (lcast != rcast)
      {
        bool instant;
        auto expanded=
            rcast ? try_expand(type, *left, *right, &instant)
                  : try_expand(duckdb::FlipComparisonExpression(type), *right,
                               *left, &instant);
        if (expanded)
        {
          expression= std::move(expanded);
          return;
        }
        if (instant)
          return; /* rewrite_cast() handles the cast */
      }
      auto l= std::move(left), r= std::move(right);
      compare_as_local({&l, &r});
      expression= duckdb::BoundComparisonExpression::Create(type, std::move(l),
                                                            std::move(r));
    }
    else if (type == duckdb::ExpressionType::COMPARE_BETWEEN)
    {
      auto &input= duckdb::BoundBetweenExpression::InputMutable(func);
      auto &lower= duckdb::BoundBetweenExpression::LowerBoundMutable(func);
      auto &upper= duckdb::BoundBetweenExpression::UpperBoundMutable(func);
      if (!is_local_to_tz_cast(*input) && !is_local_to_tz_cast(*lower) &&
          !is_local_to_tz_cast(*upper))
        return;
      bool lower_inclusive= duckdb::BoundBetweenExpression::LowerInclusive(func);
      bool upper_inclusive= duckdb::BoundBetweenExpression::UpperInclusive(func);
      if (is_instant_operand(*input))
      {
        /* x BETWEEN a AND b as two comparisons, each expanded */
        auto lo_cmp= duckdb::BoundComparisonExpression::Create(
            duckdb::BoundBetweenExpression::LowerComparisonType(lower_inclusive),
            input->Copy(), std::move(lower));
        auto hi_cmp= duckdb::BoundComparisonExpression::Create(
            duckdb::BoundBetweenExpression::UpperComparisonType(upper_inclusive),
            std::move(input), std::move(upper));
        rewrite_comparison(lo_cmp);
        rewrite_comparison(hi_cmp);
        expression= conj(duckdb::ExpressionType::CONJUNCTION_AND,
                         std::move(lo_cmp), std::move(hi_cmp));
        return;
      }
      auto i= std::move(input), lo= std::move(lower), hi= std::move(upper);
      compare_as_local({&i, &lo, &hi});
      expression= duckdb::BoundBetweenExpression::Create(
          std::move(i), std::move(lo), std::move(hi), lower_inclusive,
          upper_inclusive);
    }
  }

  /* x [NOT] IN (items): MariaDB compares a TIMESTAMP with DATETIME and
     string items as DATETIME */
  void rewrite_in(ExprPtr &expression)
  {
    auto &op= expression->Cast<duckdb::BoundOperatorExpression>();
    auto &children= op.GetChildrenMutable();
    bool any_local= is_local_to_tz_cast(*children[0]), all_constant= true;
    for (size_t i= 1; i < children.size(); i++)
    {
      if (is_local_to_tz_cast(*children[i]))
        any_local= true;
      else if (!children[i]->IsFoldable())
        all_constant= false;
    }
    if (!any_local)
      return;

    auto &x= *children[0];
    if (all_constant && is_instant_operand(x))
    {
      /* Every item becomes the instants its local time stands for */
      duckdb::vector<ExprPtr> instants;
      bool ok= true;
      for (size_t i= 1; i < children.size() && ok; i++)
      {
        auto &item= *children[i];
        if (!is_local_to_tz_cast(item))
        {
          instants.push_back(item.Copy());
          continue;
        }
        int64_t local_us;
        if (constant_local_time(item, &local_us) != ConstLocal::LOCAL)
        {
          ok= false;
          break;
        }
        auto in= local_time_instants(*zone_, local_us);
        if (in.kind == LocalTimeInstants::SINGLE ||
            in.kind == LocalTimeInstants::REPEATED)
          instants.push_back(instant_constant(in.i1));
        if (in.kind == LocalTimeInstants::REPEATED)
          instants.push_back(instant_constant(in.i2));
      }
      if (ok)
      {
        bool negated=
            expression->GetExpressionType() == duckdb::ExpressionType::COMPARE_NOT_IN;
        if (instants.empty())
        {
          /* Only skipped times: no match (NOT IN: all), NULL stays NULL */
          int64_t t= 0;
          expression=
              conj(negated ? duckdb::ExpressionType::CONJUNCTION_OR
                           : duckdb::ExpressionType::CONJUNCTION_AND,
                   compare(duckdb::ExpressionType::COMPARE_EQUAL, x, t),
                   compare(duckdb::ExpressionType::COMPARE_NOTEQUAL, x, t));
          return;
        }
        auto result= duckdb::make_uniq<duckdb::BoundOperatorExpression>(
            expression->GetExpressionType(), LogicalType::BOOLEAN);
        result->GetChildrenMutable().push_back(std::move(children[0]));
        for (auto &instant : instants)
          result->GetChildrenMutable().push_back(std::move(instant));
        expression= std::move(result);
        return;
      }
    }
    std::vector<ExprPtr *> operands;
    for (auto &child : children)
      operands.push_back(&child);
    compare_as_local(operands);
  }

  void rewrite_cast(duckdb::unique_ptr<duckdb::Expression> &expression)
  {
    auto &expr= *expression;
    if (expr.GetExpressionClass() != duckdb::ExpressionClass::BOUND_FUNCTION ||
        !duckdb::BoundCastExpression::IsCast(expr))
      return;
    auto &cast= expr.Cast<duckdb::BoundFunctionExpression>();
    const auto &target= duckdb::BoundCastExpression::TargetType(cast);
    if (target.id() == duckdb::LogicalTypeId::DECIMAL &&
        target.InternalType() == duckdb::PhysicalType::INT64 &&
        !duckdb::DecimalType::GetScale(target) &&
        duckdb::BoundCastExpression::SourceType(cast) == LogicalType::INTEGER)
    {
      auto &info= duckdb::BoundCastExpression::GetBoundCastMutable(cast);
      info.SetFunction([](duckdb::Vector &source, duckdb::Vector &result,
                          duckdb::idx_t count, duckdb::CastParameters &) {
        duckdb::UnaryExecutor::Execute<int32_t, int64_t>(
            source, result, count, [](int32_t value) { return int64_t(value); });
        return true;
      });
      info.SetStatisticsCallback(duckdb::CastStatistics::Propagate);
      return;
    }
    if (target.id() != duckdb::LogicalTypeId::TIMESTAMP_TZ)
      return;
    switch (duckdb::BoundCastExpression::SourceType(cast).id())
    {
    case duckdb::LogicalTypeId::TIMESTAMP:
    case duckdb::LogicalTypeId::DATE:
    case duckdb::LogicalTypeId::VARCHAR:
      break;
    default:
      return;
    }
    bool try_cast= duckdb::BoundCastExpression::IsTryCast(cast);
    duckdb::vector<duckdb::unique_ptr<duckdb::Expression>> children;
    children.push_back(
        std::move(duckdb::BoundCastExpression::ChildMutable(cast)));
    duckdb::FunctionBinder binder(context_);
    expression= binder.BindScalarFunction(
        duckdb::Identifier(DEFAULT_SCHEMA),
        duckdb::Identifier(try_cast ? TRY_TO_TIMESTAMPTZ : TO_TIMESTAMPTZ),
        std::move(children));
  }

  duckdb::ClientContext &context_;
  duckdb::unique_ptr<TimeZone> zone_; /* session TimeZone */
  bool text_as_number_= true;
  duckdb::LogicalOperator *root_= nullptr;
  duckdb::LogicalOperator *op_= nullptr;
  std::optional<PlanCollations> collations_;
  std::optional<PlanReals> reals_;
  std::optional<PlanDigits> digits_;
  std::optional<LargestNumbers> largest_;
  std::optional<PlanUnsigned> unsigneds_;
  /* Inside a condition or a part of one */
  bool in_condition_= false;
  std::vector<const duckdb::LogicalGet *> tables_;
  std::vector<const duckdb::LogicalCTE *> ctes_;
  /** The collations of each column of an EXCEPT or INTERSECT */
  std::unordered_map<const duckdb::LogicalOperator *, std::vector<Collation>>
      text_sets_;
  std::vector<const duckdb::LogicalCTE *> outer_values_;
};

static void rewrite_casts(duckdb::OptimizerExtensionInput &input,
                          duckdb::unique_ptr<duckdb::LogicalOperator> &plan)
{
  if (!get_bool_variable(input.context, MARIADB_TZ_RULES_VAR))
    return;
  keep_text_constants(false);
  sort_used_enums(input.context, *plan);
  MariadbCastRewriter rewriter(input.context);
  rewriter.VisitOperator(*plan);
  rewriter.join_text_sets(plan, input.optimizer.binder);
}

/* ----------------------------------------------------------------
   Registration
   ---------------------------------------------------------------- */

void register_mariadb_time_zone_functions(duckdb::DatabaseInstance &db)
{
  {
    duckdb::ScalarFunctionSet set("mariadb_unix_timestamp");
    set.AddFunction(duckdb::ScalarFunction({LogicalType::TIMESTAMP_TZ},
                                           LogicalType::BIGINT,
                                           unix_timestamp_tz_func));
    set.AddFunction(duckdb::ScalarFunction(
        {LogicalType::TIMESTAMP}, LogicalType::BIGINT,
        unix_timestamp_local_func, session_zone_bind));
    set.SetFallible();
    register_function(db, std::move(set));
  }
  {
    duckdb::ScalarFunctionSet set("mariadb_convert_tz");
    set.AddFunction(duckdb::ScalarFunction(
        {LogicalType::TIMESTAMP, LogicalType::VARCHAR, LogicalType::VARCHAR},
        LogicalType::TIMESTAMP, convert_tz_local_func, session_zone_bind));
    set.AddFunction(duckdb::ScalarFunction(
        {LogicalType::TIMESTAMP_TZ, LogicalType::VARCHAR,
         LogicalType::VARCHAR},
        LogicalType::TIMESTAMP, convert_tz_instant_func, session_zone_bind));
    set.SetFallible();
    register_function(db, std::move(set));
  }

  {
    duckdb::ScalarFunctionSet set(TEXT_TO_DOUBLE);
    set.AddFunction(duckdb::ScalarFunction(
        {LogicalType::VARCHAR}, LogicalType::DOUBLE, text_to_double_func));
    register_function(db, std::move(set));
    duckdb::ScalarFunctionSet pad(WITHOUT_TRAILING_SPACES);
    pad.AddFunction(duckdb::ScalarFunction({LogicalType::VARCHAR},
                                           LogicalType::VARCHAR,
                                           without_trailing_spaces_func));
    register_function(db, std::move(pad));
    duckdb::ScalarFunctionSet key(IS_PADDED_KEY);
    key.AddFunction(
        duckdb::ScalarFunction({LogicalType::VARCHAR, LogicalType::VARCHAR},
                               LogicalType::BOOLEAN, is_padded_key_func));
    key.SetFallible();
    register_function(db, std::move(key));
    duckdb::ScalarFunctionSet sorted(SORTED_TEXT);
    sorted.AddFunction(duckdb::ScalarFunction(
        {LogicalType::VARCHAR}, LogicalType::VARCHAR, sorted_text_func));
    register_function(db, std::move(sorted));
    duckdb::ScalarFunctionSet integer(TEXT_TO_BIGINT);
    integer.AddFunction(duckdb::ScalarFunction(
        {LogicalType::VARCHAR}, LogicalType::BIGINT, text_to_bigint_func));
    register_function(db, std::move(integer));
  }

  {
    duckdb::ScalarFunctionSet set(MARIADB_LOCAL_TIME);
    set.AddFunction(duckdb::ScalarFunction({LogicalType::TIMESTAMP_TZ},
                                           LogicalType::TIMESTAMP,
                                           local_time_func, session_zone_bind));
    for (const auto &type : {LogicalType::TIMESTAMP, LogicalType::DATE,
                             LogicalType::TIME, LogicalType::VARCHAR})
      set.AddFunction(duckdb::ScalarFunction(
          {type}, type,
          [](duckdb::DataChunk &args, duckdb::ExpressionState &,
             duckdb::Vector &result) { result.Reference(args.data[0]); }));
    register_function(db, std::move(set));
  }

  {
    duckdb::ScalarFunctionSet set("mariadb_from_unixtime");
    set.AddFunction(duckdb::ScalarFunction(
        {LogicalType::BIGINT}, LogicalType::TIMESTAMP, from_unixtime_func,
        session_zone_bind));
    register_function(db, std::move(set));
  }

  register_function(db, to_timestamptz_functions(false));
  register_function(db, to_timestamptz_functions(true));

  /*
    Text and a number: text in CASE or UNION. A comparison takes the type of the
    number then, and rewrite_text_comparison() makes it one of DOUBLEs.
  */
  duckdb::CombineTypesRule text_and_number;
  text_and_number.matches= [](const LogicalType &left,
                              const LogicalType &right) {
    auto is_number= [](const LogicalType &type) {
      return type.IsNumeric() ||
             type.id() == duckdb::LogicalTypeId::INTEGER_LITERAL;
    };
    auto is_text= [](const LogicalType &type) {
      return type.id() == duckdb::LogicalTypeId::VARCHAR ||
             type.id() == duckdb::LogicalTypeId::STRING_LITERAL;
    };
    return (is_text(left) && is_number(right)) ||
           (is_text(right) && is_number(left));
  };
  text_and_number.function= [](duckdb::LogicalTypeResolver &,
                               const LogicalType &left,
                               const LogicalType &right, LogicalType &result) {
    result= left.id() == duckdb::LogicalTypeId::VARCHAR    ? left
            : right.id() == duckdb::LogicalTypeId::VARCHAR ? right
                                                           : LogicalType::VARCHAR;
    return true;
  };
  duckdb::CastFunctionSet::Get(db).RegisterCombineTypesRule(text_and_number);

  /* COALESCE(int, float): a FLOAT has 7 digits, so MariaDB takes DOUBLE */
  duckdb::CombineTypesRule number_and_float;
  number_and_float.matches= [](const LogicalType &left,
                               const LogicalType &right) {
    const auto FLOAT= duckdb::LogicalTypeId::FLOAT;
    auto is_exact= [](const LogicalType &type) {
      return type.IsIntegral() ||
             type.id() == duckdb::LogicalTypeId::DECIMAL ||
             type.id() == duckdb::LogicalTypeId::INTEGER_LITERAL;
    };
    return (left.id() == FLOAT && is_exact(right)) ||
           (right.id() == FLOAT && is_exact(left));
  };
  number_and_float.function= [](duckdb::LogicalTypeResolver &,
                                const LogicalType &, const LogicalType &,
                                LogicalType &result) {
    result= LogicalType::DOUBLE;
    return true;
  };
  duckdb::CastFunctionSet::Get(db).RegisterCombineTypesRule(number_and_float);

  duckdb::OptimizerExtension extension;
  extension.pre_optimize_function= rewrite_casts;
  duckdb::OptimizerExtension::Register(duckdb::DBConfig::GetConfig(db),
                                       std::move(extension));
}

} // namespace myduck
