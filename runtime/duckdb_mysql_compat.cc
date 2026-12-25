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

/*
  DuckDB scalar function overloads for MariaDB-compatible behavior.

  These add missing type overloads to DuckDB builtins so that pushdown
  queries from MariaDB work without SQL text rewriting.  Registered
  once at DuckdbManager::Initialize() via register_mariadb_compat_functions().

*/

#include <my_global.h>
#include "log.h"
#include "my_time.h"

#undef UNKNOWN

#include "duckdb_mysql_compat.h"
#include "duckdb_mariadb_date.h"
#include "duckdb_mariadb_collation.h"
#include "duckdb_mariadb_enum.h"
#include "duckdb_mariadb_integer.h"
#include "duckdb_mariadb_json.h"
#include "duckdb_mariadb_round.h"
#include "mariadb_checks.h"
#include "duckdb_time_cast.h"
#include "duckdb_charset_collation.h"
#include "mariadb_dialect.h"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/common/bit_utils.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/numeric_utils.hpp"
#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <string_view>
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/common/types/blob.hpp"
#include "duckdb/common/vector/constant_vector.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector_operations/binary_executor.hpp"
#include "duckdb/common/vector_operations/unary_executor.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/function/scalar/string_common.hpp"
#include "duckdb/function/scalar/string_functions.hpp"
#include "duckdb/function/function_set.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/common/types/date.hpp"
#include "duckdb/common/types/datetime.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/client_config.hpp"
#include "duckdb/main/connection.hpp"

#include "duckdb/common/types/string_type.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/function/scalar/strftime_format.hpp"
#include "duckdb/catalog/catalog_entry/aggregate_function_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/scalar_function_catalog_entry.hpp"
#include "duckdb/parser/parsed_data/create_aggregate_function_info.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include <random>
#include "duckdb/function/scalar/regexp.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "re2/re2.h"
#include "utf8proc_wrapper.hpp"
#include "utf8proc.hpp"

namespace myduck
{

/* ================================================================
   octet_length(VARCHAR) -> BIGINT
   DuckDB builtin only has octet_length(BLOB).
   MariaDB OCTET_LENGTH() works on any string type.
   ================================================================ */

static void octet_length_varchar_func(duckdb::DataChunk &args,
                                      duckdb::ExpressionState &state,
                                      duckdb::Vector &result)
{
  auto &input= args.data[0];
  auto count= args.size();

  duckdb::UnaryExecutor::Execute<duckdb::string_t, int64_t>(
      input, result, count,
      [](duckdb::string_t s) -> int64_t { return (int64_t) s.GetSize(); });
}

/* ================================================================
   length(VARCHAR) -> BIGINT  (byte count, MariaDB semantics)
   DuckDB builtin length(VARCHAR) returns character count.
   MariaDB LENGTH() = OCTET_LENGTH() = byte count.
   We override to match MariaDB behavior for pushdown queries.
   ================================================================ */

static void length_varchar_byte_func(duckdb::DataChunk &args,
                                     duckdb::ExpressionState &state,
                                     duckdb::Vector &result)
{
  duckdb::UnaryExecutor::Execute<duckdb::string_t, int64_t>(
      args.data[0], result, args.size(),
      [](duckdb::string_t s) -> int64_t { return (int64_t) s.GetSize(); });
}

/* ================================================================
   length(BLOB) -> BIGINT
   DuckDB builtin length() only works on VARCHAR (returns char count).
   MariaDB LENGTH() = OCTET_LENGTH() = byte count.
   ================================================================ */

/* ================================================================
   ascii(VARCHAR) -> INTEGER  (first byte, MariaDB semantics)
   DuckDB builtin ascii() returns Unicode codepoint of first character.
   MariaDB ASCII() returns the numeric value of the first byte.
   ================================================================ */

static void ascii_byte_func(duckdb::DataChunk &args,
                            duckdb::ExpressionState &state,
                            duckdb::Vector &result)
{
  duckdb::UnaryExecutor::Execute<duckdb::string_t, int32_t>(
      args.data[0], result, args.size(),
      [](duckdb::string_t s) -> int32_t {
        return s.GetSize() > 0 ? (unsigned char) s.GetData()[0] : 0;
      });
}

/* ================================================================
   ord(VARCHAR) -> BIGINT  (multibyte byte-value, MariaDB semantics)
   DuckDB builtin ord() returns Unicode codepoint.
   MariaDB ORD() for multibyte characters returns
   (byte1 * 256 + byte2) * 256 + byte3 ... etc.
   For single-byte characters, same as ASCII().
   ================================================================ */

static void ord_byte_func(duckdb::DataChunk &args,
                          duckdb::ExpressionState &state,
                          duckdb::Vector &result)
{
  duckdb::UnaryExecutor::Execute<duckdb::string_t, int64_t>(
      args.data[0], result, args.size(),
      [](duckdb::string_t s) -> int64_t {
        auto data= (const unsigned char *) s.GetData();
        auto size= s.GetSize();
        if (size == 0)
          return 0;
        /* Determine UTF-8 character length from first byte */
        unsigned char c= data[0];
        int char_len= 1;
        if (c >= 0xF0)
          char_len= 4;
        else if (c >= 0xE0)
          char_len= 3;
        else if (c >= 0xC0)
          char_len= 2;
        /* Single byte — same as ASCII */
        if (char_len == 1)
          return (int64_t) c;
        /* Multibyte: (b1 * 256 + b2) * 256 + b3 ... */
        int64_t val= 0;
        for (int i= 0; i < char_len && i < (int) size; i++)
          val= val * 256 + data[i];
        return val;
      });
}

/* ================================================================
   Helper: parse MariaDB time interval string 'D H:M:S.us' into
   microseconds. Supports formats:
     'HH:MM:SS', 'HH:MM:SS.uuuuuu', 'D HH:MM:SS', 'D HH:MM:SS.uuuuuu'
   Returns total microseconds. Negative values supported via leading '-'.
   ================================================================ */

static int64_t parse_mariadb_interval_us(const char *data, size_t len)
{
  if (len == 0)
    return 0;
  bool neg= false;
  size_t i= 0;
  if (data[0] == '-')
  {
    neg= true;
    i++;
  }
  int days= 0, hours= 0, minutes= 0, seconds= 0, usec= 0;

  /* Check if there's a 'D ' prefix (day followed by space) */
  size_t space= std::string(data + i, len - i).find(' ');
  if (space != std::string::npos)
  {
    days= atoi(std::string(data + i, space).c_str());
    i+= space + 1;
  }

  /* Parse H:M:S */
  int parts[3]= {0, 0, 0};
  int pidx= 0;
  size_t num_start= i;
  for (; i <= len && pidx < 3; i++)
  {
    if (i == len || data[i] == ':' || data[i] == '.')
    {
      parts[pidx++]= atoi(std::string(data + num_start, i - num_start).c_str());
      num_start= i + 1;
      if (i < len && data[i] == '.')
      {
        i++;
        break;
      }
    }
  }
  hours= parts[0];
  minutes= parts[1];
  seconds= parts[2];

  /* Parse fractional seconds */
  if (i < len)
  {
    std::string frac(data + i, len - i);
    /* Pad to 6 digits */
    while (frac.size() < 6)
      frac+= '0';
    frac= frac.substr(0, 6);
    usec= atoi(frac.c_str());
  }

  int64_t total_us= ((int64_t) days * 86400 + (int64_t) hours * 3600 +
                      (int64_t) minutes * 60 + seconds) *
                         1000000 +
                     usec;
  return neg ? -total_us : total_us;
}

/* ================================================================
   addtime(TIMESTAMP, VARCHAR) -> TIMESTAMP
   subtime(TIMESTAMP, VARCHAR) -> TIMESTAMP
   MariaDB ADDTIME/SUBTIME accepts time interval in 'D H:M:S.us' format.
   DuckDB INTERVAL doesn't parse this format.
   ================================================================ */

static void addtime_func(duckdb::DataChunk &args,
                         duckdb::ExpressionState &,
                         duckdb::Vector &result)
{
  duckdb::BinaryExecutor::Execute<duckdb::timestamp_t, duckdb::string_t,
                                  duckdb::timestamp_t>(
      args.data[0], args.data[1], result, args.size(),
      [](duckdb::timestamp_t ts, duckdb::string_t interval_str)
          -> duckdb::timestamp_t {
        int64_t us= parse_mariadb_interval_us(interval_str.GetData(),
                                              interval_str.GetSize());
        return duckdb::timestamp_t(ts.value + us);
      });
}

static void subtime_func(duckdb::DataChunk &args,
                         duckdb::ExpressionState &,
                         duckdb::Vector &result)
{
  duckdb::BinaryExecutor::Execute<duckdb::timestamp_t, duckdb::string_t,
                                  duckdb::timestamp_t>(
      args.data[0], args.data[1], result, args.size(),
      [](duckdb::timestamp_t ts, duckdb::string_t interval_str)
          -> duckdb::timestamp_t {
        int64_t us= parse_mariadb_interval_us(interval_str.GetData(),
                                              interval_str.GetSize());
        return duckdb::timestamp_t(ts.value - us);
      });
}

/* ================================================================
   rtrim(VARCHAR, VARCHAR), ltrim(VARCHAR, VARCHAR), trim(VARCHAR, VARCHAR)
   DuckDB builtins remove individual characters from the set.
   MariaDB TRIM removes a substring pattern (e.g. TRIM(TRAILING 'xyz' FROM s)
   removes the trailing "xyz" substring, not individual x/y/z chars).
   We override the 2-arg forms for substring semantics.
   ================================================================ */

static void rtrim_substr_func(duckdb::DataChunk &args,
                              duckdb::ExpressionState &,
                              duckdb::Vector &result)
{
  duckdb::BinaryExecutor::Execute<duckdb::string_t, duckdb::string_t,
                                  duckdb::string_t>(
      args.data[0], args.data[1], result, args.size(),
      [&](duckdb::string_t s, duckdb::string_t pat) -> duckdb::string_t {
        auto data= s.GetData();
        auto slen= (int64_t) s.GetSize();
        auto plen= (int64_t) pat.GetSize();
        if (plen == 0 || plen > slen)
          return s;
        /* Single char — same as DuckDB default behavior */
        if (plen == 1)
        {
          auto c= pat.GetData()[0];
          while (slen > 0 && data[slen - 1] == c)
            slen--;
          return duckdb::StringVector::AddString(result, data, slen);
        }
        /* Multi-char: remove trailing substring repeatedly */
        auto pdata= pat.GetData();
        while (slen >= plen &&
               memcmp(data + slen - plen, pdata, plen) == 0)
          slen-= plen;
        return duckdb::StringVector::AddString(result, data, slen);
      });
}

static void ltrim_substr_func(duckdb::DataChunk &args,
                              duckdb::ExpressionState &,
                              duckdb::Vector &result)
{
  duckdb::BinaryExecutor::Execute<duckdb::string_t, duckdb::string_t,
                                  duckdb::string_t>(
      args.data[0], args.data[1], result, args.size(),
      [&](duckdb::string_t s, duckdb::string_t pat) -> duckdb::string_t {
        auto data= s.GetData();
        auto slen= (int64_t) s.GetSize();
        auto plen= (int64_t) pat.GetSize();
        int64_t start= 0;
        if (plen == 0 || plen > slen)
          return s;
        if (plen == 1)
        {
          auto c= pat.GetData()[0];
          while (start < slen && data[start] == c)
            start++;
          return duckdb::StringVector::AddString(result, data + start,
                                                 slen - start);
        }
        auto pdata= pat.GetData();
        while (start + plen <= slen &&
               memcmp(data + start, pdata, plen) == 0)
          start+= plen;
        return duckdb::StringVector::AddString(result, data + start,
                                               slen - start);
      });
}

static void length_blob_func(duckdb::DataChunk &args,
                             duckdb::ExpressionState &state,
                             duckdb::Vector &result)
{
  auto &input= args.data[0];
  auto count= args.size();

  duckdb::UnaryExecutor::Execute<duckdb::string_t, int64_t>(
      input, result, count,
      [](duckdb::string_t s) -> int64_t { return (int64_t) s.GetSize(); });
}

/* ================================================================
   json_contains(json, candidate, path) -> BOOLEAN
   DuckDB has json_contains(json, candidate) -- 2-arg.
   MariaDB JSON_CONTAINS(json, candidate, path) -- 3-arg, extracts
   path first then checks containment.
   Implemented as: json_contains(json_extract(json, path), candidate)
   ================================================================ */

static void json_contains_3arg_func(duckdb::DataChunk &args,
                                    duckdb::ExpressionState &state,
                                    duckdb::Vector &result)
{
  auto &json_vec= args.data[0];
  auto &candidate_vec= args.data[1];
  auto &path_vec= args.data[2];

  duckdb::TernaryExecutor::Execute<duckdb::string_t, duckdb::string_t,
                                   duckdb::string_t, bool>(
      json_vec, candidate_vec, path_vec, result,
      [](duckdb::string_t json, duckdb::string_t candidate,
         duckdb::string_t path) -> bool {
        /* Minimal implementation: delegate to DuckDB's own functions
           would require a ClientContext which we don't have here.
           For now, return false -- placeholder for proper implementation. */
        (void) json;
        (void) candidate;
        (void) path;
        return false;
      });
}

/* ================================================================
   hex / oct / bin helper functions
   ================================================================ */

namespace {

using namespace duckdb;

/* ---- Hex byte writers ---- */

static void WriteHexBytes(uint64_t x, char *&output, idx_t buffer_size)
{
  idx_t offset= buffer_size * 4;
  for (; offset >= 4; offset -= 4)
  {
    uint8_t byte= (x >> (offset - 4)) & 0x0F;
    *output= Blob::HEX_TABLE[byte];
    output++;
  }
}

template <class T>
static void WriteHugeIntHexBytes(T x, char *&output, idx_t buffer_size)
{
  idx_t offset= buffer_size * 4;
  auto upper= x.upper;
  auto lower= x.lower;

  for (; offset >= 68; offset -= 4)
  {
    uint8_t byte= (upper >> (offset - 68)) & 0x0F;
    *output= Blob::HEX_TABLE[byte];
    output++;
  }

  for (; offset >= 4; offset -= 4)
  {
    uint8_t byte= (lower >> (offset - 4)) & 0x0F;
    *output= Blob::HEX_TABLE[byte];
    output++;
  }
}

/* ---- Binary (bin) byte writers ---- */

static void WriteBinBytes(uint64_t x, char *&output, idx_t buffer_size)
{
  idx_t offset= buffer_size;
  for (; offset >= 1; offset -= 1)
  {
    *output= NumericCast<char>(((x >> (offset - 1)) & 0x01) + '0');
    output++;
  }
}

template <class T>
static void WriteHugeIntBinBytes(T x, char *&output, idx_t buffer_size)
{
  auto upper= x.upper;
  auto lower= x.lower;
  idx_t offset= buffer_size;

  for (; offset >= 65; offset -= 1)
  {
    *output= ((upper >> (offset - 65)) & 0x01) + '0';
    output++;
  }

  for (; offset >= 1; offset -= 1)
  {
    *output= ((lower >> (offset - 1)) & 0x01) + '0';
    output++;
  }
}

/* ---- Octal byte writers ---- */

static void WriteOctBytes(uint64_t x, char *&output, idx_t buffer_size)
{
  idx_t offset= buffer_size * 3;
  for (; offset >= 3; offset -= 3)
  {
    uint8_t byte= (x >> (offset - 3)) & 0x07;
    *output= Blob::HEX_TABLE[byte];
    output++;
  }
}

/* ================================================================
   Hex operator structs
   ================================================================ */

struct HexStrOperator {
  template <class INPUT_TYPE, class RESULT_TYPE>
  static RESULT_TYPE Operation(INPUT_TYPE input, StringHeap &heap)
  {
    auto data= input.GetData();
    auto size= input.GetSize();

    auto target= heap.EmptyString(size * 2);
    auto output= target.GetDataWriteable();

    for (idx_t i= 0; i < size; ++i)
    {
      *output= Blob::HEX_TABLE[(data[i] >> 4) & 0x0F];
      output++;
      *output= Blob::HEX_TABLE[data[i] & 0x0F];
      output++;
    }

    target.Finalize();
    return target;
  }
};

struct HexIntegralOperator {
  template <class INPUT_TYPE, class RESULT_TYPE>
  static RESULT_TYPE Operation(INPUT_TYPE input, StringHeap &heap)
  {
    auto num_leading_zero=
        CountZeros<uint64_t>::Leading(static_cast<uint64_t>(input));
    idx_t num_bits_to_check= 64 - num_leading_zero;
    D_ASSERT(num_bits_to_check <= sizeof(INPUT_TYPE) * 8);

    idx_t buffer_size= (num_bits_to_check + 3) / 4;

    if (buffer_size == 0)
    {
      auto target= heap.EmptyString(1);
      auto output= target.GetDataWriteable();
      *output= '0';
      target.Finalize();
      return target;
    }

    D_ASSERT(buffer_size > 0);
    auto target= heap.EmptyString(buffer_size);
    auto output= target.GetDataWriteable();

    WriteHexBytes(static_cast<uint64_t>(input), output, buffer_size);

    target.Finalize();
    return target;
  }
};

struct HexHugeIntOperator {
  template <class INPUT_TYPE, class RESULT_TYPE>
  static RESULT_TYPE Operation(INPUT_TYPE input, StringHeap &heap)
  {
    idx_t num_leading_zero=
        CountZeros<hugeint_t>::Leading(UnsafeNumericCast<hugeint_t>(input));
    idx_t buffer_size= sizeof(INPUT_TYPE) * 2 - (num_leading_zero / 4);

    if (buffer_size == 0)
    {
      auto target= heap.EmptyString(1);
      auto output= target.GetDataWriteable();
      *output= '0';
      target.Finalize();
      return target;
    }

    D_ASSERT(buffer_size > 0);
    auto target= heap.EmptyString(buffer_size);
    auto output= target.GetDataWriteable();

    WriteHugeIntHexBytes<hugeint_t>(input, output, buffer_size);

    target.Finalize();
    return target;
  }
};

struct HexUhugeIntOperator {
  template <class INPUT_TYPE, class RESULT_TYPE>
  static RESULT_TYPE Operation(INPUT_TYPE input, StringHeap &heap)
  {
    idx_t num_leading_zero=
        CountZeros<uhugeint_t>::Leading(UnsafeNumericCast<uhugeint_t>(input));
    idx_t buffer_size= sizeof(INPUT_TYPE) * 2 - (num_leading_zero / 4);

    if (buffer_size == 0)
    {
      auto target= heap.EmptyString(1);
      auto output= target.GetDataWriteable();
      *output= '0';
      target.Finalize();
      return target;
    }

    D_ASSERT(buffer_size > 0);
    auto target= heap.EmptyString(buffer_size);
    auto output= target.GetDataWriteable();

    WriteHugeIntHexBytes<uhugeint_t>(input, output, buffer_size);

    target.Finalize();
    return target;
  }
};

struct HexFloatOperator {
  template <class INPUT_TYPE, class RESULT_TYPE>
  static RESULT_TYPE Operation(INPUT_TYPE input, StringHeap &heap)
  {
    int64_t input_integer= std::round(input);
    return HexIntegralOperator::Operation<int64_t, string_t>(input_integer,
                                                             heap);
  }
};

/* ================================================================
   Oct operator structs
   ================================================================ */

struct OctIntegralOperator {
  template <class INPUT_TYPE, class RESULT_TYPE>
  static RESULT_TYPE Operation(INPUT_TYPE input, StringHeap &heap)
  {
    auto num_leading_zero=
        CountZeros<uint64_t>::Leading(static_cast<uint64_t>(input));
    idx_t num_bits_to_check= 64 - num_leading_zero;
    D_ASSERT(num_bits_to_check <= sizeof(INPUT_TYPE) * 8);

    idx_t buffer_size= (num_bits_to_check + 2) / 3;

    if (buffer_size == 0)
    {
      auto target= heap.EmptyString(1);
      auto output= target.GetDataWriteable();
      *output= '0';
      target.Finalize();
      return target;
    }

    D_ASSERT(buffer_size > 0);
    auto target= heap.EmptyString(buffer_size);
    auto output= target.GetDataWriteable();

    WriteOctBytes(static_cast<uint64_t>(input), output, buffer_size);

    target.Finalize();
    return target;
  }
};

/* MariaDB works in 64 bits here and limits larger numbers */
struct OctHugeIntOperator {
  template <class INPUT_TYPE, class RESULT_TYPE>
  static RESULT_TYPE Operation(INPUT_TYPE input, StringHeap &heap)
  {
    uint64_t bits= UINT64_MAX;
    if (input >= INPUT_TYPE(0))
    {
      if (input <= INPUT_TYPE(0, UINT64_MAX))
        bits= static_cast<uint64_t>(input);
    }
    else if (input >= INPUT_TYPE(INT64_MIN))
      bits= static_cast<uint64_t>(static_cast<int64_t>(input));
    else
      bits= static_cast<uint64_t>(INT64_MIN);
    return OctIntegralOperator::Operation<uint64_t, RESULT_TYPE>(bits, heap);
  }
};

struct OctUhugeIntOperator {
  template <class INPUT_TYPE, class RESULT_TYPE>
  static RESULT_TYPE Operation(INPUT_TYPE input, StringHeap &heap)
  {
    return OctIntegralOperator::Operation<uint64_t, RESULT_TYPE>(
        input <= INPUT_TYPE(UINT64_MAX) ? static_cast<uint64_t>(input)
                                        : UINT64_MAX,
        heap);
  }
};

struct OctFloatOperator {
  template <class INPUT_TYPE, class RESULT_TYPE>
  static RESULT_TYPE Operation(INPUT_TYPE input, StringHeap &heap)
  {
    int64_t input_integer= std::round(input);
    return OctIntegralOperator::Operation<int64_t, string_t>(input_integer,
                                                             heap);
  }
};

struct OctStrOperator {
  template <class INPUT_TYPE, class RESULT_TYPE>
  static RESULT_TYPE Operation(INPUT_TYPE input, StringHeap &heap)
  {
    double d;
    std::string tmp(input.GetData(), input.GetSize());
    char *end= nullptr;
    errno= 0;
    d= strtod(tmp.c_str(), &end);
    bool success= (errno == 0 && end != tmp.c_str());
    if (!success)
    {
      auto target= heap.EmptyString(1);
      auto output= target.GetDataWriteable();
      *output= '0';
      target.Finalize();
      return target;
    }
    else
    {
      return OctFloatOperator::Operation<double, RESULT_TYPE>(d, heap);
    }
  }
};

/* ================================================================
   Bin (binary) operator structs
   ================================================================ */

struct BinaryIntegralOperator {
  template <class INPUT_TYPE, class RESULT_TYPE>
  static RESULT_TYPE Operation(INPUT_TYPE input, StringHeap &heap)
  {
    auto num_leading_zero=
        CountZeros<uint64_t>::Leading(static_cast<uint64_t>(input));
    idx_t num_bits_to_check= 64 - num_leading_zero;
    D_ASSERT(num_bits_to_check <= sizeof(INPUT_TYPE) * 8);

    idx_t buffer_size= num_bits_to_check;

    if (buffer_size == 0)
    {
      auto target= heap.EmptyString(1);
      auto output= target.GetDataWriteable();
      *output= '0';
      target.Finalize();
      return target;
    }

    D_ASSERT(buffer_size > 0);
    auto target= heap.EmptyString(buffer_size);
    auto output= target.GetDataWriteable();

    WriteBinBytes(static_cast<uint64_t>(input), output, buffer_size);

    target.Finalize();
    return target;
  }
};

struct BinaryHugeIntOperator {
  template <class INPUT_TYPE, class RESULT_TYPE>
  static RESULT_TYPE Operation(INPUT_TYPE input, StringHeap &heap)
  {
    auto num_leading_zero=
        CountZeros<hugeint_t>::Leading(UnsafeNumericCast<hugeint_t>(input));
    idx_t buffer_size= sizeof(INPUT_TYPE) * 8 - num_leading_zero;

    if (buffer_size == 0)
    {
      auto target= heap.EmptyString(1);
      auto output= target.GetDataWriteable();
      *output= '0';
      target.Finalize();
      return target;
    }

    auto target= heap.EmptyString(buffer_size);
    auto output= target.GetDataWriteable();

    WriteHugeIntBinBytes<hugeint_t>(input, output, buffer_size);

    target.Finalize();
    return target;
  }
};

struct BinaryUhugeIntOperator {
  template <class INPUT_TYPE, class RESULT_TYPE>
  static RESULT_TYPE Operation(INPUT_TYPE input, StringHeap &heap)
  {
    auto num_leading_zero=
        CountZeros<uhugeint_t>::Leading(UnsafeNumericCast<uhugeint_t>(input));
    idx_t buffer_size= sizeof(INPUT_TYPE) * 8 - num_leading_zero;

    if (buffer_size == 0)
    {
      auto target= heap.EmptyString(1);
      auto output= target.GetDataWriteable();
      *output= '0';
      target.Finalize();
      return target;
    }

    auto target= heap.EmptyString(buffer_size);
    auto output= target.GetDataWriteable();

    WriteHugeIntBinBytes<uhugeint_t>(input, output, buffer_size);

    target.Finalize();
    return target;
  }
};

struct BinaryFloatOperator {
  template <class INPUT_TYPE, class RESULT_TYPE>
  static RESULT_TYPE Operation(INPUT_TYPE input, StringHeap &heap)
  {
    int64_t input_integer= std::round(input);
    return BinaryIntegralOperator::Operation<int64_t, string_t>(input_integer,
                                                                heap);
  }
};

struct BinaryStrOperator {
  template <class INPUT_TYPE, class RESULT_TYPE>
  static RESULT_TYPE Operation(INPUT_TYPE input, StringHeap &heap)
  {
    double d;
    std::string tmp(input.GetData(), input.GetSize());
    char *end= nullptr;
    errno= 0;
    d= strtod(tmp.c_str(), &end);
    bool success= (errno == 0 && end != tmp.c_str());
    if (!success)
    {
      auto target= heap.EmptyString(1);
      auto output= target.GetDataWriteable();
      *output= '0';
      target.Finalize();
      return target;
    }
    else
    {
      return BinaryFloatOperator::Operation<double, RESULT_TYPE>(d, heap);
    }
  }
};

/* ================================================================
   Template wrapper functions for UnaryExecutor::ExecuteString
   ================================================================ */

template <class INPUT, class OP>
static void ToHexFunction(DataChunk &args, ExpressionState &state,
                          Vector &result)
{
  D_ASSERT(args.ColumnCount() == 1);
  auto &input= args.data[0];
  idx_t count= args.size();
  UnaryExecutor::ExecuteString<INPUT, string_t, OP>(input, result, count);
}

template <class INPUT, class OP>
static void ToBinaryFunction(DataChunk &args, ExpressionState &state,
                             Vector &result)
{
  D_ASSERT(args.ColumnCount() == 1);
  auto &input= args.data[0];
  idx_t count= args.size();
  UnaryExecutor::ExecuteString<INPUT, string_t, OP>(input, result, count);
}

template <class INPUT, class OP>
static void ToOctFunction(DataChunk &args, ExpressionState &state,
                          Vector &result)
{
  D_ASSERT(args.ColumnCount() == 1);
  auto &input= args.data[0];
  idx_t count= args.size();
  UnaryExecutor::ExecuteString<INPUT, string_t, OP>(input, result, count);
}

} /* anonymous namespace */

/* ================================================================
   locate(substr, str) -> BIGINT
   locate(substr, str, pos) -> BIGINT
   MariaDB LOCATE(substr, str [, pos]) returns the position of the
   first occurrence of substr in str, starting at position pos (1-based).
   This is the reversed argument order of DuckDB's instr(str, substr).
   ================================================================ */

static bool starts_character(char c) { return (c & 0xC0) != 0x80; }

static int64_t locate(duckdb::string_t needle, duckdb::string_t haystack,
                      int64_t position)
{
  const std::string_view text(haystack.GetData(), haystack.GetSize());
  const std::string_view part(needle.GetData(), needle.GetSize());
  if (position < 1)
    return 0;
  size_t start= 0;
  for (int64_t skipped= 1; skipped < position; skipped++)
  {
    if (start == text.size())
      return 0;
    do
      start++;
    while (start < text.size() && !starts_character(text[start]));
  }
  const size_t found= text.find(part, start);
  if (found == std::string_view::npos)
    return 0;
  return position + std::count_if(text.begin() + start, text.begin() + found,
                                  starts_character);
}

/*
  In a collation without case. Accents count: MariaDB compares pieces with the
  same number of bytes, so it does not find 'e' in 'é'.
*/
static int64_t locate_any_case(duckdb::string_t needle,
                               duckdb::string_t haystack, int64_t position)
{
  thread_local std::string lower_needle, lower_haystack;
  auto to_lower= [](duckdb::string_t text, std::string &out) {
    out.resize(duckdb::LowerLength(text.GetData(), text.GetSize()));
    duckdb::LowerCase(text.GetData(), text.GetSize(), out.data());
    return duckdb::string_t(out.data(), (uint32_t) out.size());
  };
  return locate(to_lower(needle, lower_needle),
                to_lower(haystack, lower_haystack), position);
}

template <int64_t (*LOCATE)(duckdb::string_t, duckdb::string_t, int64_t)>
static void locate_2arg_func(duckdb::DataChunk &args,
                             duckdb::ExpressionState &,
                             duckdb::Vector &result)
{
  duckdb::BinaryExecutor::Execute<duckdb::string_t, duckdb::string_t,
                                  int64_t>(
      args.data[0], args.data[1], result, args.size(),
      [](duckdb::string_t needle, duckdb::string_t haystack) {
        return LOCATE(needle, haystack, 1);
      });
}

template <int64_t (*LOCATE)(duckdb::string_t, duckdb::string_t, int64_t)>
static void locate_3arg_func(duckdb::DataChunk &args,
                             duckdb::ExpressionState &,
                             duckdb::Vector &result)
{
  duckdb::TernaryExecutor::Execute<duckdb::string_t, duckdb::string_t,
                                   int64_t, int64_t>(
      args.data[0], args.data[1], args.data[2], result, LOCATE);
}

/* A binary collation wins, and literals have the one of the session */
static bool ignores_case(duckdb::ClientContext &context,
                         const duckdb::Expression &first,
                         const duckdb::Expression &second)
{
  bool any_case= false, binary= false;
  auto note= [&](const std::string &collation) {
    if (!collation.empty())
      (duckdb::StringUtil::Contains(duckdb::StringUtil::Lower(collation),
                                    "nocase")
           ? any_case
           : binary)= true;
  };
  for (const auto *text : {&first, &second})
    if (text->GetReturnType().id() == duckdb::LogicalTypeId::VARCHAR)
      note(duckdb::StringType::GetCollation(text->GetReturnType()));
  duckdb::Value collation;
  if (!any_case && !binary &&
      context.TryGetCurrentSetting("default_collation", collation))
    note(collation.ToString());
  return any_case && !binary;
}

static duckdb::unique_ptr<duckdb::FunctionData>
bind_locate(duckdb::BindScalarFunctionInput &input)
{
  auto &arguments= input.GetArguments();
  const bool any_case=
      ignores_case(input.GetClientContext(), *arguments[0], *arguments[1]);
  if (any_case && arguments.size() == 3)
    input.GetBoundFunction().SetFunctionCallback(
        locate_3arg_func<locate_any_case>);
  else if (any_case)
    input.GetBoundFunction().SetFunctionCallback(
        locate_2arg_func<locate_any_case>);
  return nullptr;
}

/* The text before (after, for a negative count) the count-th delimiter */
static duckdb::string_t substring_index(duckdb::string_t input,
                                        duckdb::string_t delimiter,
                                        int64_t count)
{
  const std::string_view text(input.GetData(), input.GetSize());
  const std::string_view part(delimiter.GetData(), delimiter.GetSize());
  if (part.empty() || count == 0)
    return duckdb::string_t("", 0);
  size_t position= count > 0 ? 0 : text.size();
  while (count > 0)
  {
    const size_t found= text.find(part, position);
    if (found == std::string_view::npos)
      return input;
    if (--count == 0)
      return duckdb::string_t(input.GetData(), (uint32_t) found);
    position= found + part.size();
  }
  while (true)
  {
    const size_t found=
        position < part.size() ? std::string_view::npos
                               : text.rfind(part, position - part.size());
    if (found == std::string_view::npos)
      return input;
    if (++count == 0)
      return duckdb::string_t(
          input.GetData() + found + part.size(),
          (uint32_t) (text.size() - found - part.size()));
    position= found;
  }
}

static void substring_index_func(duckdb::DataChunk &args,
                                 duckdb::ExpressionState &,
                                 duckdb::Vector &result)
{
  duckdb::TernaryExecutor::Execute<duckdb::string_t, duckdb::string_t,
                                   int64_t, duckdb::string_t>(
      args.data[0], args.data[1], args.data[2], result,
      [&](duckdb::string_t input, duckdb::string_t delimiter, int64_t count) {
        return duckdb::StringVector::AddString(
            result, substring_index(input, delimiter, count));
      });
}

static void register_substring_index_function(
    duckdb::Catalog &catalog, duckdb::CatalogTransaction transaction)
{
  duckdb::ScalarFunction function(
      "mariadb_substring_index",
      {duckdb::LogicalType::VARCHAR, duckdb::LogicalType::VARCHAR,
       duckdb::LogicalType::BIGINT},
      duckdb::LogicalType::VARCHAR, substring_index_func);
  duckdb::CreateScalarFunctionInfo info(std::move(function));
  info.on_conflict= duckdb::OnCreateConflict::REPLACE_ON_CONFLICT;
  catalog.CreateFunction(transaction, info);
}

/* ================================================================
   regexp_replace(VARCHAR, VARCHAR, VARCHAR) -> VARCHAR

   MariaDB REGEXP_REPLACE replaces ALL matches (global), unlike DuckDB's
   native 3-arg form which replaces only the first.  We reuse DuckDB's
   native bind-data / local-state so a constant pattern is compiled once
   at bind time (RegexInitLocalState) instead of per row.

   Invalid-pattern behavior mirrors MariaDB:
     - constant pattern  -> RegexLocalState ctor throws (query error);
     - non-constant       -> per-row NULL.
   ================================================================ */

static duckdb::unique_ptr<duckdb::FunctionData>
regexp_find_bind(duckdb::BindScalarFunctionInput &input)
{
  auto &arguments= input.GetArguments();
  duckdb_re2::RE2::Options options;
  options.set_log_errors(false);
  options.set_case_sensitive(
      !ignores_case(input.GetClientContext(), *arguments[0], *arguments[1]));
  std::string constant;
  const bool is_constant= duckdb::regexp_util::TryParseConstantPattern(
      input.TryGetConstant(1), constant);
  return duckdb::make_uniq<duckdb::RegexpMatchesBindData>(options, constant,
                                                          is_constant);
}

/* '$' is the place before a newline at the end as well */
static bool has_newline_before_end(const duckdb_re2::RE2 &re, const char *text,
                                   size_t size)
{
  return size && text[size - 1] == '\n' &&
         re.pattern().find('$') != std::string::npos;
}

static void replace_all(std::string &text, const duckdb_re2::RE2 &re,
                        duckdb::string_t replace)
{
  const duckdb_re2::StringPiece with(replace.GetData(), replace.GetSize());
  if (duckdb_re2::RE2::GlobalReplace(&text, re, with) ||
      !has_newline_before_end(re, text.data(), text.size()))
    return;
  text.pop_back();
  duckdb_re2::RE2::GlobalReplace(&text, re, with);
  text+= '\n';
}

/* Calls the visitor with the first match in each string, or an empty one */
template <class RESULT, class VISITOR>
static void regexp_find(duckdb::DataChunk &args, duckdb::ExpressionState &state,
                        duckdb::Vector &result, VISITOR visitor)
{
  const auto &info= state.expr.Cast<duckdb::BoundFunctionExpression>()
                        .BindInfo()
                        ->Cast<duckdb::RegexpMatchesBindData>();
  auto find= [&](const duckdb_re2::RE2 &re, const duckdb::string_t &text) {
    duckdb_re2::StringPiece match(nullptr, 0);
    size_t size= text.GetSize();
    if (re.ok() &&
        !re.Match(duckdb_re2::StringPiece(text.GetData(), size), 0, size,
                  duckdb_re2::RE2::UNANCHORED, &match, 1) &&
        has_newline_before_end(re, text.GetData(), size))
      re.Match(duckdb_re2::StringPiece(text.GetData(), size - 1), 0, size - 1,
               duckdb_re2::RE2::UNANCHORED, &match, 1);
    return match;
  };
  if (info.constant_pattern)
  {
    const auto &re= duckdb::ExecuteFunctionState::GetFunctionState(state)
                        ->Cast<duckdb::RegexLocalState>()
                        .constant_pattern;
    duckdb::UnaryExecutor::Execute<duckdb::string_t, RESULT>(
        args.data[0], result, args.size(), [&](duckdb::string_t text) {
          return visitor(text, find(re, text));
        });
    return;
  }
  duckdb::BinaryExecutor::Execute<duckdb::string_t, duckdb::string_t, RESULT>(
      args.data[0], args.data[1], result, args.size(),
      [&](duckdb::string_t text, duckdb::string_t pattern) {
        const duckdb_re2::RE2 re(
            duckdb_re2::StringPiece(pattern.GetData(), pattern.GetSize()),
            info.options);
        return visitor(text, find(re, text));
      });
}

static void regexp_instr_func(duckdb::DataChunk &args,
                              duckdb::ExpressionState &state,
                              duckdb::Vector &result)
{
  regexp_find<int32_t>(
      args, state, result,
      [](const duckdb::string_t &text,
         duckdb_re2::StringPiece match) -> int32_t {
        if (!match.data())
          return 0;
        return 1 + (int32_t) std::count_if(text.GetData(), match.data(),
                                           starts_character);
      });
}

static void regexp_substr_func(duckdb::DataChunk &args,
                               duckdb::ExpressionState &state,
                               duckdb::Vector &result)
{
  regexp_find<duckdb::string_t>(
      args, state, result,
      [&](const duckdb::string_t &, duckdb_re2::StringPiece match) {
        return duckdb::StringVector::AddString(
            result, match.data() ? match.data() : "", match.size());
      });
}

static duckdb::unique_ptr<duckdb::FunctionData>
regexp_replace_bind(duckdb::BindScalarFunctionInput &input)
{
  auto &arguments= input.GetArguments();
  auto data= duckdb::make_uniq<duckdb::RegexpReplaceBindData>();
  data->constant_pattern= duckdb::regexp_util::TryParseConstantPattern(
      input.TryGetConstant(1), data->constant_string);
  data->global_replace= true;
  data->options.set_log_errors(false);
  data->options.set_case_sensitive(
      !ignores_case(input.GetClientContext(), *arguments[0], *arguments[1]));
  return duckdb::unique_ptr<duckdb::FunctionData>(std::move(data));
}

static void regexp_replace_global_func(duckdb::DataChunk &args,
                                       duckdb::ExpressionState &state,
                                       duckdb::Vector &result)
{
  auto &func_expr= state.expr.Cast<duckdb::BoundFunctionExpression>();
  auto &info= func_expr.BindInfo()->Cast<duckdb::RegexpReplaceBindData>();

  auto &strings= args.data[0];
  auto &patterns= args.data[1];
  auto &replaces= args.data[2];

  if (info.constant_pattern)
  {
    auto &lstate= duckdb::ExecuteFunctionState::GetFunctionState(state)
                      ->Cast<duckdb::RegexLocalState>();
    duckdb::BinaryExecutor::Execute<duckdb::string_t, duckdb::string_t,
                                    duckdb::string_t>(
        strings, replaces, result,
        [&](duckdb::string_t input, duckdb::string_t replace) {
          std::string s= input.GetString();
          replace_all(s, lstate.constant_pattern, replace);
          return duckdb::StringVector::AddString(result, s);
        });
  }
  else
  {
    duckdb::TernaryExecutor::Execute<duckdb::string_t, duckdb::string_t,
                                     duckdb::string_t, duckdb::string_t>(
        strings, patterns, replaces, result,
        [&](duckdb::string_t input, duckdb::string_t pattern,
            duckdb::string_t replace) -> duckdb::optional<duckdb::string_t> {
          duckdb_re2::RE2 re(
              duckdb_re2::StringPiece(pattern.GetData(), pattern.GetSize()),
              info.options);
          if (!re.ok())
            return duckdb::nullopt;
          std::string s= input.GetString();
          replace_all(s, re, replace);
          return duckdb::StringVector::AddString(result, s);
        });
  }
}

/* ================================================================
   WEEK(date, mode) / YEARWEEK(date, mode)
   DuckDB builtins only accept a single argument. MariaDB pushes
   down the 2-arg form which carries the week-format mode.

   Logic ported from MariaDB sql_time.cc / sql-common/my_time.c:
   calc_daynr(), calc_days_in_year(), calc_weekday(), calc_week().
   ================================================================ */

/* MariaDB week_behaviour bit flags (sql/sql_time.h) */
static constexpr uint32_t MC_WEEK_MONDAY_FIRST= 1;
static constexpr uint32_t MC_WEEK_YEAR= 2;
static constexpr uint32_t MC_WEEK_FIRST_WEEKDAY= 4;

static uint32_t mc_week_mode(uint32_t mode)
{
  uint32_t week_format= (mode & 7);
  if (!(week_format & MC_WEEK_MONDAY_FIRST))
    week_format^= MC_WEEK_FIRST_WEEKDAY;
  return week_format;
}

static uint32_t mc_calc_days_in_year(uint32_t year)
{
  return ((year & 3) == 0 && (year % 100 || (year % 400 == 0 && year)))
             ? 366
             : 365;
}

static long mc_calc_daynr(uint32_t year, uint32_t month, uint32_t day)
{
  long delsum;
  int temp;
  int y= (int) year;

  if (y == 0 && month == 0)
    return 0;
  delsum= (long) (365 * y + 31 * ((int) month - 1) + (int) day);
  if (month <= 2)
    y--;
  else
    delsum-= (long) ((int) month * 4 + 23) / 10;
  temp= (int) ((y / 100 + 1) * 3) / 4;
  return delsum + y / 4 - temp;
}

static int mc_calc_weekday(long daynr, bool sunday_first_day_of_week)
{
  return (int) ((daynr + 5L + (sunday_first_day_of_week ? 1L : 0L)) % 7);
}

static uint32_t mc_calc_week(uint32_t l_year, uint32_t l_month, uint32_t l_day,
                             uint32_t week_behaviour, uint32_t *year)
{
  uint32_t days;
  long daynr= mc_calc_daynr(l_year, l_month, l_day);
  long first_daynr= mc_calc_daynr(l_year, 1, 1);
  bool monday_first= (week_behaviour & MC_WEEK_MONDAY_FIRST) != 0;
  bool week_year= (week_behaviour & MC_WEEK_YEAR) != 0;
  bool first_weekday= (week_behaviour & MC_WEEK_FIRST_WEEKDAY) != 0;

  uint32_t weekday= (uint32_t) mc_calc_weekday(first_daynr, !monday_first);
  *year= l_year;

  if (l_month == 1 && l_day <= 7 - weekday)
  {
    if (!week_year &&
        ((first_weekday && weekday != 0) ||
         (!first_weekday && weekday >= 4)))
      return 0;
    week_year= true;
    (*year)--;
    first_daynr-= (days= mc_calc_days_in_year(*year));
    weekday= (weekday + 53 * 7 - days) % 7;
  }

  if ((first_weekday && weekday != 0) ||
      (!first_weekday && weekday >= 4))
    days= daynr - (first_daynr + (7 - weekday));
  else
    days= daynr - (first_daynr - weekday);

  if (week_year && days >= 52 * 7)
  {
    weekday= (weekday + mc_calc_days_in_year(*year)) % 7;
    if ((!first_weekday && weekday < 4) ||
        (first_weekday && weekday == 0))
    {
      (*year)++;
      return 1;
    }
  }
  return days / 7 + 1;
}

/*
  The week of DATE_FORMAT(): %U, %u, %V, %v and the year of %X, %x. The week
  behaviours are those of make_date_time() in sql/item_timefunc.cc.
*/
uint32_t mariadb_format_week(uint32_t year, uint32_t month, uint32_t day,
                             char specifier, uint32_t *week_year)
{
  uint32_t behaviour= 0;
  switch (specifier)
  {
  case 'U':
    behaviour= MC_WEEK_FIRST_WEEKDAY;
    break;
  case 'u':
    behaviour= MC_WEEK_MONDAY_FIRST;
    break;
  case 'V':
  case 'X':
    behaviour= MC_WEEK_YEAR | MC_WEEK_FIRST_WEEKDAY;
    break;
  default:
    behaviour= MC_WEEK_YEAR | MC_WEEK_MONDAY_FIRST;
  }
  return mc_calc_week(year, month, day, behaviour, week_year);
}

/* WEEK(DATE, INTEGER) -> BIGINT */
static void week_2arg_date_func(duckdb::DataChunk &args,
                                duckdb::ExpressionState &,
                                duckdb::Vector &result)
{
  duckdb::BinaryExecutor::Execute<duckdb::date_t, int32_t, int64_t>(
      args.data[0], args.data[1], result, args.size(),
      [](duckdb::date_t d, int32_t mode) -> int64_t {
        int32_t y, m, day;
        duckdb::Date::Convert(d, y, m, day);
        uint32_t year;
        return (int64_t) mc_calc_week((uint32_t) y, (uint32_t) m,
                                      (uint32_t) day,
                                      mc_week_mode((uint32_t) mode), &year);
      });
}

/* WEEK(TIMESTAMP, INTEGER) -> BIGINT */
static void week_2arg_ts_func(duckdb::DataChunk &args,
                              duckdb::ExpressionState &,
                              duckdb::Vector &result)
{
  duckdb::BinaryExecutor::Execute<duckdb::timestamp_t, int32_t, int64_t>(
      args.data[0], args.data[1], result, args.size(),
      [](duckdb::timestamp_t ts, int32_t mode) -> int64_t {
        int32_t y, m, day;
        duckdb::Date::Convert(duckdb::Timestamp::GetDate(ts), y, m, day);
        uint32_t year;
        return (int64_t) mc_calc_week((uint32_t) y, (uint32_t) m,
                                      (uint32_t) day,
                                      mc_week_mode((uint32_t) mode), &year);
      });
}

/* YEARWEEK(DATE, INTEGER) -> BIGINT */
static void yearweek_2arg_date_func(duckdb::DataChunk &args,
                                    duckdb::ExpressionState &,
                                    duckdb::Vector &result)
{
  duckdb::BinaryExecutor::Execute<duckdb::date_t, int32_t, int64_t>(
      args.data[0], args.data[1], result, args.size(),
      [](duckdb::date_t d, int32_t mode) -> int64_t {
        int32_t y, m, day;
        duckdb::Date::Convert(d, y, m, day);
        uint32_t year;
        uint32_t week= mc_calc_week(
            (uint32_t) y, (uint32_t) m, (uint32_t) day,
            mc_week_mode((uint32_t) mode) | MC_WEEK_YEAR, &year);
        return (int64_t) (week + year * 100);
      });
}

/* YEARWEEK(TIMESTAMP, INTEGER) -> BIGINT */
static void yearweek_2arg_ts_func(duckdb::DataChunk &args,
                                  duckdb::ExpressionState &,
                                  duckdb::Vector &result)
{
  duckdb::BinaryExecutor::Execute<duckdb::timestamp_t, int32_t, int64_t>(
      args.data[0], args.data[1], result, args.size(),
      [](duckdb::timestamp_t ts, int32_t mode) -> int64_t {
        int32_t y, m, day;
        duckdb::Date::Convert(duckdb::Timestamp::GetDate(ts), y, m, day);
        uint32_t year;
        uint32_t week= mc_calc_week(
            (uint32_t) y, (uint32_t) m, (uint32_t) day,
            mc_week_mode((uint32_t) mode) | MC_WEEK_YEAR, &year);
        return (int64_t) (week + year * 100);
      });
}

/* ================================================================
   TO_DAYS(date) -> BIGINT
   MariaDB day number since year 0. DuckDB's builtin to_days(BIGINT)
   constructs an INTERVAL instead, and has no date/string overload.
   Relation: to_days(d) = epoch_days(d) + 719528
   (since MariaDB TO_DAYS('1970-01-01') = 719528).
   ================================================================ */

static constexpr int64_t MC_TO_DAYS_EPOCH_OFFSET= 719528;

static void to_days_date_func(duckdb::DataChunk &args,
                              duckdb::ExpressionState &,
                              duckdb::Vector &result)
{
  duckdb::UnaryExecutor::Execute<duckdb::date_t, int64_t>(
      args.data[0], result, args.size(),
      [](duckdb::date_t d) -> int64_t {
        return (int64_t) duckdb::Date::EpochDays(d) + MC_TO_DAYS_EPOCH_OFFSET;
      });
}

static void to_days_varchar_func(duckdb::DataChunk &args,
                                 duckdb::ExpressionState &,
                                 duckdb::Vector &result)
{
  duckdb::UnaryExecutor::Execute<duckdb::string_t, int64_t>(
      args.data[0], result, args.size(),
      [](duckdb::string_t s) -> duckdb::optional<int64_t> {
        MYSQL_TIME time;
        MYSQL_TIME_STATUS status;
        my_time_status_init(&status);
        duckdb::date_t date;
        if (str_to_datetime_or_date(s.GetData(), s.GetSize(), &time, 0,
                                    &status) ||
            !duckdb::Date::TryFromDate((int32_t) time.year, (int32_t) time.month,
                                       (int32_t) time.day, date))
          return {};
        return (int64_t) duckdb::Date::EpochDays(date) +
               MC_TO_DAYS_EPOCH_OFFSET;
      });
}

/* ================================================================
   DAYOFWEEK(date) / WEEKDAY(date)
   DuckDB's dayofweek is 0=Sunday..6=Saturday; MariaDB DAYOFWEEK is
   1=Sunday..7=Saturday and WEEKDAY is 0=Monday..6=Sunday.
   Derived from ISO day-of-week (1=Monday..7=Sunday):
     DAYOFWEEK = (iso % 7) + 1
     WEEKDAY   = iso - 1
   ================================================================ */

static void dayofweek_date_func(duckdb::DataChunk &args,
                                duckdb::ExpressionState &,
                                duckdb::Vector &result)
{
  duckdb::UnaryExecutor::Execute<duckdb::date_t, int64_t>(
      args.data[0], result, args.size(),
      [](duckdb::date_t d) -> int64_t {
        return (int64_t) (duckdb::Date::ExtractISODayOfTheWeek(d) % 7) + 1;
      });
}

static void dayofweek_ts_func(duckdb::DataChunk &args,
                              duckdb::ExpressionState &,
                              duckdb::Vector &result)
{
  duckdb::UnaryExecutor::Execute<duckdb::timestamp_t, int64_t>(
      args.data[0], result, args.size(),
      [](duckdb::timestamp_t ts) -> int64_t {
        duckdb::date_t d= duckdb::Timestamp::GetDate(ts);
        return (int64_t) (duckdb::Date::ExtractISODayOfTheWeek(d) % 7) + 1;
      });
}

static void weekday_date_func(duckdb::DataChunk &args,
                              duckdb::ExpressionState &,
                              duckdb::Vector &result)
{
  duckdb::UnaryExecutor::Execute<duckdb::date_t, int64_t>(
      args.data[0], result, args.size(),
      [](duckdb::date_t d) -> int64_t {
        return (int64_t) duckdb::Date::ExtractISODayOfTheWeek(d) - 1;
      });
}

static void weekday_ts_func(duckdb::DataChunk &args,
                            duckdb::ExpressionState &,
                            duckdb::Vector &result)
{
  duckdb::UnaryExecutor::Execute<duckdb::timestamp_t, int64_t>(
      args.data[0], result, args.size(),
      [](duckdb::timestamp_t ts) -> int64_t {
        duckdb::date_t d= duckdb::Timestamp::GetDate(ts);
        return (int64_t) duckdb::Date::ExtractISODayOfTheWeek(d) - 1;
      });
}

/* ================================================================
   MARIADB_DATETIME(x, today) -> TIMESTAMP / TIMESTAMPTZ
   Converts an argument the way MariaDB turns it into a DATETIME for
   UNIX_TIMESTAMP(): numbers like 20240101 or 20240101123000(.5),
   strings in MariaDB date/datetime formats (a TIME string is invalid,
   as in MariaDB), and TIME values (taken on `today`). Invalid input
   gives NULL. TIMESTAMPTZ passes through unchanged; DATE and TIMESTAMP
   are widened. The result is naive wall-clock time that
   mariadb_unix_timestamp() (duckdb_mariadb_tz.cc) reads in the session
   time zone.
   ================================================================ */

static bool mysql_time_to_timestamp(const MYSQL_TIME &tm,
                                    duckdb::timestamp_t &out)
{
  duckdb::date_t date;
  if (!duckdb::Date::TryFromDate((int32_t) tm.year, (int32_t) tm.month,
                                 (int32_t) tm.day, date))
    return false;
  int64_t micros=
      (tm.hour * 3600LL + tm.minute * 60LL + tm.second) * 1000000LL +
      (int64_t) tm.second_part;
  return duckdb::Timestamp::TryFromDatetime(date, duckdb::dtime_t(micros),
                                            out);
}

static bool number_to_timestamp(longlong nr, ulong sec_part,
                                duckdb::timestamp_t &out)
{
  if (nr < 0)
    return false;
  MYSQL_TIME tm;
  int was_cut;
  if (number_to_datetime_or_date(nr, sec_part, &tm, 0, &was_cut) < 0)
    return false;
  return mysql_time_to_timestamp(tm, out);
}

/* Apply a conversion that may yield NULL to (value, today) pairs. */
template <class T, class FUNC>
static void execute_to_timestamp(duckdb::DataChunk &args,
                                 duckdb::Vector &result, FUNC fun)
{
  duckdb::BinaryExecutor::Execute<T, duckdb::date_t, duckdb::timestamp_t>(
      args.data[0], args.data[1], result, args.size(),
      [&](T value, duckdb::date_t today)
          -> duckdb::optional<duckdb::timestamp_t> {
        duckdb::timestamp_t ts;
        if (!fun(value, today, ts))
          return {};
        return ts;
      });
}

static void mariadb_datetime_bigint_func(duckdb::DataChunk &args,
                                         duckdb::ExpressionState &,
                                         duckdb::Vector &result)
{
  execute_to_timestamp<int64_t>(
      args, result,
      [](int64_t nr, duckdb::date_t, duckdb::timestamp_t &out) {
        return number_to_timestamp((longlong) nr, 0, out);
      });
}

static void mariadb_datetime_double_func(duckdb::DataChunk &args,
                                         duckdb::ExpressionState &,
                                         duckdb::Vector &result)
{
  execute_to_timestamp<double>(
      args, result,
      [](double nr, duckdb::date_t, duckdb::timestamp_t &out) {
        if (!(nr >= 0 && nr < 1e15))
          return false;
        double whole= std::floor(nr);
        ulong sec_part= (ulong) std::llround((nr - whole) * 1e6);
        if (sec_part > 999999)
          sec_part= 999999;
        return number_to_timestamp((longlong) whole, sec_part, out);
      });
}

static void mariadb_datetime_varchar_func(duckdb::DataChunk &args,
                                          duckdb::ExpressionState &,
                                          duckdb::Vector &result)
{
  execute_to_timestamp<duckdb::string_t>(
      args, result,
      [](duckdb::string_t str, duckdb::date_t, duckdb::timestamp_t &out) {
        MYSQL_TIME tm;
        MYSQL_TIME_STATUS status;
        my_time_status_init(&status);
        if (str_to_datetime_or_date(str.GetData(), str.GetSize(), &tm, 0,
                                    &status))
          return false;
        return mysql_time_to_timestamp(tm, out);
      });
}

static duckdb::optional<duckdb::timestamp_t> midnight_plus(duckdb::date_t date,
                                                          duckdb::dtime_t time)
{
  duckdb::timestamp_t out;
  if (!duckdb::Value::IsFinite(date) ||
      !duckdb::Timestamp::TryFromDatetime(date, time, out))
    return duckdb::optional<duckdb::timestamp_t>();
  return out;
}

static void mariadb_datetime_time_func(duckdb::DataChunk &args,
                                       duckdb::ExpressionState &,
                                       duckdb::Vector &result)
{
  duckdb::BinaryExecutor::Execute<duckdb::dtime_t, duckdb::date_t,
                                  duckdb::timestamp_t>(
      args.data[0], args.data[1], result, args.size(),
      [](duckdb::dtime_t t, duckdb::date_t today) {
        return midnight_plus(today, t);
      });
}

static void mariadb_datetime_date_func(duckdb::DataChunk &args,
                                       duckdb::ExpressionState &,
                                       duckdb::Vector &result)
{
  duckdb::BinaryExecutor::Execute<duckdb::date_t, duckdb::date_t,
                                  duckdb::timestamp_t>(
      args.data[0], args.data[1], result, args.size(),
      [](duckdb::date_t d, duckdb::date_t) {
        return midnight_plus(d, duckdb::dtime_t(0));
      });
}

static void mariadb_datetime_identity_func(duckdb::DataChunk &args,
                                           duckdb::ExpressionState &,
                                           duckdb::Vector &result)
{
  result.Reference(args.data[0]);
}

static void register_mariadb_datetime_function(
    duckdb::Catalog &catalog, duckdb::CatalogTransaction transaction)
{
  using duckdb::LogicalType;
  duckdb::ScalarFunctionSet set("mariadb_datetime");
  set.AddFunction(duckdb::ScalarFunction(
      {LogicalType::TIMESTAMP_TZ, LogicalType::DATE}, LogicalType::TIMESTAMP_TZ,
      mariadb_datetime_identity_func));
  set.AddFunction(duckdb::ScalarFunction(
      {LogicalType::TIMESTAMP, LogicalType::DATE}, LogicalType::TIMESTAMP,
      mariadb_datetime_identity_func));
  set.AddFunction(duckdb::ScalarFunction(
      {LogicalType::DATE, LogicalType::DATE}, LogicalType::TIMESTAMP,
      mariadb_datetime_date_func));
  set.AddFunction(duckdb::ScalarFunction(
      {LogicalType::TIME, LogicalType::DATE}, LogicalType::TIMESTAMP,
      mariadb_datetime_time_func));
  set.AddFunction(duckdb::ScalarFunction(
      {LogicalType::BIGINT, LogicalType::DATE}, LogicalType::TIMESTAMP,
      mariadb_datetime_bigint_func));
  set.AddFunction(duckdb::ScalarFunction(
      {LogicalType::DOUBLE, LogicalType::DATE}, LogicalType::TIMESTAMP,
      mariadb_datetime_double_func));
  set.AddFunction(duckdb::ScalarFunction(
      {LogicalType::VARCHAR, LogicalType::DATE}, LogicalType::TIMESTAMP,
      mariadb_datetime_varchar_func));
  set.SetFallible();
  duckdb::CreateScalarFunctionInfo info(std::move(set));
  info.on_conflict= duckdb::OnCreateConflict::ALTER_ON_CONFLICT;
  catalog.CreateFunction(transaction, info);

}

struct StrToDateFormat
{
  std::vector<duckdb::StrpTimeFormat> formats;
  std::vector<duckdb::StrpTimeFormat> short_year_formats;
  std::vector<bool> has_ampm;
  bool twelve_hour= false;
  bool has_date= false;
  bool has_time= false;
  bool two_digit_year= false;
  bool four_digit_year= false;
};

static bool str_to_date_prepare(const std::string &mysql,
                                StrToDateFormat &result)
{
  std::string duck;
  std::vector<size_t> time_cuts;
  size_t last_specifier_end= 0;
  bool date_after_time= false;
  result= StrToDateFormat();
  for (size_t i= 0; i < mysql.size(); i++)
  {
    char c= mysql[i];
    if (c != '%')
    {
      duck+= c;
      continue;
    }
    if (++i == mysql.size())
      return false;
    const char *date_part= nullptr;
    const char *time_part= nullptr;
    auto add_time= [&](const char *part) {
      if (last_specifier_end > 0)
        time_cuts.push_back(last_specifier_end);
      duck+= part;
      result.has_time= true;
      last_specifier_end= duck.size();
    };
    switch (mysql[i])
    {
    case 'Y': date_part= "%Y"; result.four_digit_year= true; break;
    case 'y': date_part= "%y"; result.two_digit_year= true; break;
    case 'm': date_part= "%m"; break;
    case 'c': date_part= "%-m"; break;
    case 'd': date_part= "%d"; break;
    case 'e': date_part= "%-d"; break;
    case 'M': date_part= "%B"; break;
    case 'b': date_part= "%b"; break;
    case 'j': date_part= "%j"; break;
    case 'a': date_part= "%a"; break;
    case 'W': date_part= "%A"; break;
    case 'w': date_part= "%w"; break;
    case 'H': time_part= "%H"; break;
    case 'k': time_part= "%-H"; break;
    case 'h':
    case 'I': time_part= "%I"; result.twelve_hour= true; break;
    case 'l': time_part= "%-I"; result.twelve_hour= true; break;
    case 'i': time_part= "%M"; break;
    case 'S':
    case 's': time_part= "%S"; break;
    case 'f': time_part= "%f"; break;
    case 'p': time_part= "%p"; break;
    case 'T': time_part= "%H:%M:%S"; break;
    case 'r':
      add_time("%I");
      add_time(":%M");
      add_time(":%S");
      add_time(" %p");
      result.twelve_hour= true;
      break;
    case '%': duck+= "%%"; break;
    case 'D': case 'U': case 'u': case 'V': case 'v': case 'X': case 'x':
      return false;
    default:
      duck+= mysql[i];
      break;
    }
    if (date_part)
    {
      date_after_time= date_after_time || result.has_time;
      duck+= date_part;
      result.has_date= true;
      last_specifier_end= duck.size();
    }
    if (time_part)
      add_time(time_part);
  }
  if (!result.has_date && !result.has_time)
    return false;
  std::vector<std::string> candidates{duck};
  if (!date_after_time)
    for (auto cut= time_cuts.rbegin(); cut != time_cuts.rend(); ++cut)
      candidates.push_back(duck.substr(0, *cut));
  for (auto &candidate : candidates)
  {
    std::string short_year;
    bool ampm= false;
    for (size_t i= 0; i < candidate.size(); i++)
    {
      short_year+= candidate[i];
      if (candidate[i] != '%' || i + 1 == candidate.size())
        continue;
      char spec= candidate[++i];
      ampm= ampm || spec == 'p';
      short_year+= spec == 'Y' ? 'y' : spec;
    }
    duckdb::StrpTimeFormat format;
    format.format_specifier= candidate;
    if (!duckdb::StrTimeFormat::ParseFormatSpecifier(candidate, format).empty())
      return false;
    result.formats.push_back(std::move(format));
    duckdb::StrpTimeFormat short_format;
    short_format.format_specifier= short_year;
    if (!duckdb::StrTimeFormat::ParseFormatSpecifier(short_year, short_format).empty())
      return false;
    result.short_year_formats.push_back(std::move(short_format));
    result.has_ampm.push_back(ampm);
  }
  return true;
}

static bool str_to_date_parse_one(const duckdb::StrpTimeFormat &format,
                                  const char *data, size_t size,
                                  duckdb::StrpTimeFormat::ParseResult &parsed,
                                  bool allow_trailing)
{
  size_t leading= 0;
  while (leading < size && duckdb::StringUtil::CharacterIsSpace(data[leading]))
    leading++;
  if (format.Parse(data, size, parsed))
    return !parsed.is_special;
  if (!allow_trailing || !parsed.error_position.IsValid() ||
      parsed.error_message.find("trailing characters") == std::string::npos)
    return false;
  auto consumed= leading + parsed.error_position.GetIndex();
  parsed= duckdb::StrpTimeFormat::ParseResult();
  return consumed < size && format.Parse(data, consumed, parsed) &&
         !parsed.is_special;
}

static bool str_to_date_parse(const StrToDateFormat &format,
                              duckdb::string_t input,
                              duckdb::StrpTimeFormat::ParseResult &parsed)
{
  const char *data= input.GetData();
  size_t size= input.GetSize();
  size_t used= 0;
  bool ok= str_to_date_parse_one(format.formats[0], data, size, parsed, true);
  for (size_t i= 1; !ok && i < format.formats.size(); i++)
  {
    parsed= duckdb::StrpTimeFormat::ParseResult();
    ok= str_to_date_parse_one(format.formats[i], data, size, parsed, false);
    used= i;
  }
  if (!ok)
    return false;
  if (format.twelve_hour && !format.has_ampm[used])
    parsed.data[3]%= 12;
  auto &year= parsed.data[0];
  if (format.two_digit_year && year == 1969)
    year= 2069;
  else if (format.four_digit_year && year >= 0 && year < 100)
  {
    duckdb::StrpTimeFormat::ParseResult short_parsed;
    if (str_to_date_parse_one(format.short_year_formats[used], data, size,
                              short_parsed, used == 0))
      year+= year < 70 ? 2000 : 1900;
  }
  return true;
}

struct StrToDateBindData : public duckdb::FunctionData
{
  StrToDateBindData(bool constant_p, const StrToDateFormat &format_p,
                    const std::string &format_string_p)
      : constant(constant_p), format(format_p), format_string(format_string_p)
  {
  }

  bool constant;
  StrToDateFormat format;
  std::string format_string;

  duckdb::unique_ptr<duckdb::FunctionData> Copy() const override
  {
    return duckdb::make_uniq<StrToDateBindData>(constant, format,
                                                format_string);
  }

  bool Equals(const duckdb::FunctionData &other_p) const override
  {
    auto &other= other_p.Cast<StrToDateBindData>();
    return constant == other.constant && format_string == other.format_string;
  }
};

template <class T>
static bool str_to_date_convert(duckdb::StrpTimeFormat::ParseResult &parsed,
                                T &out);

template <>
bool str_to_date_convert(duckdb::StrpTimeFormat::ParseResult &parsed,
                         duckdb::date_t &out)
{
  return parsed.TryToDate(out);
}

template <>
bool str_to_date_convert(duckdb::StrpTimeFormat::ParseResult &parsed,
                         duckdb::dtime_t &out)
{
  return parsed.TryToTime(out);
}

template <>
bool str_to_date_convert(duckdb::StrpTimeFormat::ParseResult &parsed,
                         duckdb::timestamp_t &out)
{
  return parsed.TryToTimestamp(out);
}

template <class T>
static void str_to_date_func(duckdb::DataChunk &args,
                             duckdb::ExpressionState &state,
                             duckdb::Vector &result)
{
  auto &func_expr= state.expr.Cast<duckdb::BoundFunctionExpression>();
  auto &info= func_expr.BindInfo()->Cast<StrToDateBindData>();
  if (info.constant)
  {
    duckdb::UnaryExecutor::Execute<duckdb::string_t, T>(
        args.data[0], result, args.size(),
        [&](duckdb::string_t input) -> duckdb::optional<T> {
          duckdb::StrpTimeFormat::ParseResult parsed;
          T out;
          if (!str_to_date_parse(info.format, input, parsed) ||
              !str_to_date_convert(parsed, out))
            return duckdb::nullopt;
          return out;
        });
    return;
  }
  duckdb::BinaryExecutor::Execute<duckdb::string_t, duckdb::string_t, T>(
      args.data[0], args.data[1], result, args.size(),
      [&](duckdb::string_t input,
          duckdb::string_t mysql_format) -> duckdb::optional<T> {
        StrToDateFormat format;
        duckdb::StrpTimeFormat::ParseResult parsed;
        T out;
        if (!str_to_date_prepare(mysql_format.GetString(), format))
          throw duckdb::InvalidInputException(
              "str_to_date: unsupported format '%s'", mysql_format.GetString());
        if (!format.has_date)
          throw duckdb::InvalidInputException(
              "str_to_date: a time-only format must be a constant");
        if (!str_to_date_parse(format, input, parsed) ||
            !str_to_date_convert(parsed, out))
          return duckdb::nullopt;
        return out;
      });
}

static duckdb::unique_ptr<duckdb::FunctionData>
str_to_date_bind(duckdb::BindScalarFunctionInput &input)
{
  auto &bound_function= input.GetBoundFunction();
  auto constant= input.TryGetConstant(1);
  StrToDateFormat format;
  if (!constant || constant->IsNull() ||
      constant->type().id() != duckdb::LogicalTypeId::VARCHAR)
    return duckdb::make_uniq<StrToDateBindData>(false, format, std::string());
  std::string format_string= constant->ToString();
  if (!str_to_date_prepare(format_string, format))
    throw duckdb::InvalidInputException(
        "str_to_date: unsupported format '%s'", format_string);
  if (format.has_date && !format.has_time)
  {
    bound_function.SetReturnType(duckdb::LogicalType::DATE);
    bound_function.SetFunctionCallback(str_to_date_func<duckdb::date_t>);
  }
  else if (format.has_time && !format.has_date)
  {
    bound_function.SetReturnType(duckdb::LogicalType::TIME);
    bound_function.SetFunctionCallback(str_to_date_func<duckdb::dtime_t>);
  }
  return duckdb::make_uniq<StrToDateBindData>(true, format, format_string);
}

static void mariadb_rand_func(duckdb::DataChunk &args,
                              duckdb::ExpressionState &,
                              duckdb::Vector &result)
{
  thread_local std::mt19937_64 engine(std::random_device{}());
  std::uniform_real_distribution<double> dist(0.0, 1.0);
  result.SetVectorType(duckdb::VectorType::FLAT_VECTOR);
  auto writer= duckdb::FlatVector::Writer<double>(result, args.size());
  for (duckdb::idx_t i= 0; i < args.size(); i++)
    writer.WriteValue(dist(engine));
}

static void register_str_to_date_rand_functions(
    duckdb::Catalog &catalog, duckdb::CatalogTransaction transaction)
{
  {
    duckdb::ScalarFunctionSet set("str_to_date");
    duckdb::ScalarFunction str_to_date_function(
        {duckdb::LogicalType::VARCHAR, duckdb::LogicalType::VARCHAR},
        duckdb::LogicalType::TIMESTAMP,
        str_to_date_func<duckdb::timestamp_t>, str_to_date_bind);
    str_to_date_function.SetFallible();
    set.AddFunction(std::move(str_to_date_function));
    duckdb::CreateScalarFunctionInfo info(std::move(set));
    info.on_conflict= duckdb::OnCreateConflict::ALTER_ON_CONFLICT;
    catalog.CreateFunction(transaction, info);
  }
  {
    duckdb::ScalarFunctionSet set("rand");
    duckdb::ScalarFunction rand_function({}, duckdb::LogicalType::DOUBLE,
                                         mariadb_rand_func);
    rand_function.SetVolatile();
    set.AddFunction(std::move(rand_function));
    duckdb::CreateScalarFunctionInfo info(std::move(set));
    info.on_conflict= duckdb::OnCreateConflict::ALTER_ON_CONFLICT;
    catalog.CreateFunction(transaction, info);
  }
}

static int64_t mariadb_date_number(duckdb::date_t d)
{
  int32_t year, month, day;
  duckdb::Date::Convert(d, year, month, day);
  return int64_t(year) * 10000 + month * 100 + day;
}

template <class T, bool SUBTRACT>
static void mariadb_date_plus_number_func(duckdb::DataChunk &args,
                                          duckdb::ExpressionState &,
                                          duckdb::Vector &result)
{
  duckdb::BinaryExecutor::Execute<duckdb::date_t, T, int64_t>(
      args.data[0], args.data[1], result, args.size(),
      [](duckdb::date_t d, T n) -> int64_t {
        return SUBTRACT ? mariadb_date_number(d) - int64_t(n)
                        : mariadb_date_number(d) + int64_t(n);
      });
}

template <class T>
static void mariadb_number_plus_date_func(duckdb::DataChunk &args,
                                          duckdb::ExpressionState &,
                                          duckdb::Vector &result)
{
  duckdb::BinaryExecutor::Execute<T, duckdb::date_t, int64_t>(
      args.data[0], args.data[1], result, args.size(),
      [](T n, duckdb::date_t d) -> int64_t {
        return int64_t(n) + mariadb_date_number(d);
      });
}

static void mariadb_date_minus_date_func(duckdb::DataChunk &args,
                                         duckdb::ExpressionState &,
                                         duckdb::Vector &result)
{
  duckdb::BinaryExecutor::Execute<duckdb::date_t, duckdb::date_t, int64_t>(
      args.data[0], args.data[1], result, args.size(),
      [](duckdb::date_t a, duckdb::date_t b) -> int64_t {
        return mariadb_date_number(a) - mariadb_date_number(b);
      });
}

static void copy_scalar_function_set(duckdb::Catalog &catalog,
                                     duckdb::CatalogTransaction transaction,
                                     const char *from, const char *to)
{
  auto &schema= catalog.GetSchema(transaction, duckdb::Identifier(DEFAULT_SCHEMA));
  auto entry= schema.GetEntry(transaction,
                              duckdb::CatalogType::SCALAR_FUNCTION_ENTRY,
                              duckdb::Identifier(from));
  if (!entry)
    throw duckdb::InternalException("function %s is missing", from);
  duckdb::ScalarFunctionSet set(to);
  for (auto &function :
       entry->Cast<duckdb::ScalarFunctionCatalogEntry>().functions.functions)
    set.AddFunction(function);
  duckdb::CreateScalarFunctionInfo info(std::move(set));
  info.on_conflict= duckdb::OnCreateConflict::REPLACE_ON_CONFLICT;
  catalog.CreateFunction(transaction, info);
}

static void register_date_number_arith_functions(
    duckdb::Catalog &catalog, duckdb::CatalogTransaction transaction)
{
  using duckdb::LogicalType;
  copy_scalar_function_set(catalog, transaction, "+", "duckdb_native_add");
  copy_scalar_function_set(catalog, transaction, "-", "duckdb_native_subtract");
  {
    duckdb::ScalarFunctionSet set("+");
    set.AddFunction(duckdb::ScalarFunction(
        {LogicalType::DATE, LogicalType::INTEGER}, LogicalType::BIGINT,
        mariadb_date_plus_number_func<int32_t, false>));
    set.AddFunction(duckdb::ScalarFunction(
        {LogicalType::INTEGER, LogicalType::DATE}, LogicalType::BIGINT,
        mariadb_number_plus_date_func<int32_t>));
    set.SetFallible();
    duckdb::CreateScalarFunctionInfo info(std::move(set));
    info.on_conflict= duckdb::OnCreateConflict::ALTER_ON_CONFLICT;
    catalog.CreateFunction(transaction, info);
  }
  {
    duckdb::ScalarFunctionSet set("-");
    set.AddFunction(duckdb::ScalarFunction(
        {LogicalType::DATE, LogicalType::INTEGER}, LogicalType::BIGINT,
        mariadb_date_plus_number_func<int32_t, true>));
    set.AddFunction(duckdb::ScalarFunction(
        {LogicalType::DATE, LogicalType::DATE}, LogicalType::BIGINT,
        mariadb_date_minus_date_func));
    set.SetFallible();
    duckdb::CreateScalarFunctionInfo info(std::move(set));
    info.on_conflict= duckdb::OnCreateConflict::ALTER_ON_CONFLICT;
    catalog.CreateFunction(transaction, info);
  }
}

/* ================================================================
   Registration
   ================================================================ */

static duckdb::scalar_function_t
null_if_any_argument_is_null(duckdb::scalar_function_t native)
{
  return [native= std::move(native)](duckdb::DataChunk &args,
                                     duckdb::ExpressionState &state,
                                     duckdb::Vector &result) {
    for (const auto &input : args.data)
    {
      if (input.GetVectorType() == duckdb::VectorType::CONSTANT_VECTOR &&
          duckdb::ConstantVector::IsNull(input))
      {
        duckdb::ConstantVector::SetNull(result, duckdb::count_t(args.size()));
        return;
      }
    }

    native(args, state, result);
    for (const auto &input : args.data)
    {
      if (input.GetVectorType() == duckdb::VectorType::FLAT_VECTOR)
      {
        const auto &input_mask= duckdb::FlatVector::Validity(input);
        if (input_mask.CanHaveNull())
        {
          result.Flatten();
          auto &result_mask= duckdb::FlatVector::ValidityMutable(result);
          result_mask.EnsureWritable();
          result_mask.Combine(input_mask, args.size());
        }
      }
      else if (input.GetVectorType() != duckdb::VectorType::CONSTANT_VECTOR)
      {
        auto entries= input.Validity();
        if (entries.CanHaveNull())
        {
          result.Flatten();
          auto &result_mask= duckdb::FlatVector::ValidityMutable(result);
          result_mask.EnsureWritable();
          for (duckdb::idx_t i= 0; i < args.size(); i++)
          {
            if (!entries.IsValid(i))
              result_mask.SetInvalid(i);
          }
        }
      }
    }
  };
}

static void register_concat_function(duckdb::Catalog &catalog,
                                      duckdb::CatalogTransaction transaction)
{
  auto function= duckdb::ConcatFun::GetFunction();
  function.SetFunctionCallback(
      null_if_any_argument_is_null(function.GetFunctionCallback()));
  duckdb::ScalarFunctionSet set("concat");
  set.AddFunction(std::move(function));
  duckdb::CreateScalarFunctionInfo info(std::move(set));
  info.on_conflict= duckdb::OnCreateConflict::ALTER_ON_CONFLICT;
  catalog.CreateFunction(transaction, info);
}

static duckdb::resolve_scalar_types_t native_least_greatest[2];

template <int NATIVE>
static void
resolve_least_greatest(duckdb::ResolveScalarFunctionTypesInput &input)
{
  native_least_greatest[NATIVE](input);
  auto &function= input.GetBoundFunction();
  function.SetFunctionCallback(
      null_if_any_argument_is_null(function.GetFunctionCallback()));
}

template <int NATIVE>
static void register_least_greatest(duckdb::Catalog &catalog,
                                    duckdb::CatalogTransaction transaction,
                                    const char *name)
{
  auto &schema= catalog.GetSchema(transaction, duckdb::Identifier(DEFAULT_SCHEMA));
  auto entry= schema.GetEntry(transaction,
                              duckdb::CatalogType::SCALAR_FUNCTION_ENTRY,
                              duckdb::Identifier(name));
  if (!entry)
    throw duckdb::InternalException("function %s is missing", name);
  duckdb::ScalarFunctionSet set{duckdb::Identifier(name)};
  for (auto &native :
       entry->Cast<duckdb::ScalarFunctionCatalogEntry>().functions.functions)
  {
    duckdb::ScalarFunction function= *native;
    if (!function.HasResolveTypesCallback())
      throw duckdb::InternalException("function %s has changed", name);
    native_least_greatest[NATIVE]= function.GetResolveTypesCallback();
    function.SetResolveTypesCallback(resolve_least_greatest<NATIVE>);
    function.SetStatisticsCallback(nullptr);
    set.AddFunction(std::move(function));
  }
  duckdb::CreateScalarFunctionInfo info(std::move(set));
  info.on_conflict= duckdb::OnCreateConflict::ALTER_ON_CONFLICT;
  catalog.CreateFunction(transaction, info);
}

template <class FUNCTION>
static void null_outside_domain(duckdb::DataChunk &args,
                                duckdb::ExpressionState &,
                                duckdb::Vector &result)
{
  duckdb::UnaryExecutor::Execute<double, double>(
      args.data[0], result, args.size(),
      [](double value) -> duckdb::optional<double> {
        if (!FUNCTION::defined(value))
          return duckdb::optional<double>();
        return FUNCTION::compute(value);
      });
}

struct SquareRoot
{
  static bool defined(double x) { return x >= 0; }
  static double compute(double x) { return std::sqrt(x); }
};

struct NaturalLogarithm
{
  static bool defined(double x) { return x > 0; }
  static double compute(double x) { return std::log(x); }
};

struct BinaryLogarithm
{
  static bool defined(double x) { return x > 0; }
  static double compute(double x) { return std::log2(x); }
};

struct DecimalLogarithm
{
  static bool defined(double x) { return x > 0; }
  static double compute(double x) { return std::log10(x); }
};

static void logarithm_with_base(duckdb::DataChunk &args,
                                duckdb::ExpressionState &,
                                duckdb::Vector &result)
{
  duckdb::BinaryExecutor::Execute<double, double, double>(
      args.data[0], args.data[1], result, args.size(),
      [](double base, double value) -> duckdb::optional<double> {
        const double divisor= base > 0 ? std::log(base) : 0;
        if (divisor == 0 || !(value > 0))
          return duckdb::optional<double>();
        return std::log(value) / divisor;
      });
}

static void register_math_functions(duckdb::Catalog &catalog,
                                    duckdb::CatalogTransaction transaction)
{
  using duckdb::LogicalType;
  auto add= [&](duckdb::ScalarFunctionSet set) {
    duckdb::CreateScalarFunctionInfo info(std::move(set));
    info.on_conflict= duckdb::OnCreateConflict::REPLACE_ON_CONFLICT;
    catalog.CreateFunction(transaction, info);
  };
  auto unary= [&](const char *name, duckdb::scalar_function_t function) {
    duckdb::ScalarFunctionSet set{duckdb::Identifier(name)};
    set.AddFunction(duckdb::ScalarFunction({LogicalType::DOUBLE},
                                           LogicalType::DOUBLE,
                                           std::move(function)));
    return set;
  };
  add(unary("sqrt", null_outside_domain<SquareRoot>));
  add(unary("ln", null_outside_domain<NaturalLogarithm>));
  add(unary("log2", null_outside_domain<BinaryLogarithm>));
  add(unary("log10", null_outside_domain<DecimalLogarithm>));
  auto log= unary("log", null_outside_domain<NaturalLogarithm>);
  log.AddFunction(duckdb::ScalarFunction(
      {LogicalType::DOUBLE, LogicalType::DOUBLE}, LogicalType::DOUBLE,
      logarithm_with_base));
  add(std::move(log));
}

struct WeekFormatBindData : public duckdb::FunctionData
{
  explicit WeekFormatBindData(int32_t format_arg) : format(format_arg) {}

  duckdb::unique_ptr<duckdb::FunctionData> Copy() const override
  {
    return duckdb::make_uniq<WeekFormatBindData>(format);
  }

  bool Equals(const duckdb::FunctionData &other) const override
  {
    return format == other.Cast<WeekFormatBindData>().format;
  }

  const int32_t format;
};

static duckdb::unique_ptr<duckdb::FunctionData>
bind_week_format(duckdb::BindScalarFunctionInput &input)
{
  duckdb::Value value;
  auto &context= input.GetClientContext();
  const bool set= duckdb::ClientConfig::GetConfig(context).GetUserVariable(
      duckdb::Identifier("mariadb_default_week_format"), value);
  return duckdb::make_uniq<WeekFormatBindData>(
      set && !value.IsNull() ? value.GetValue<int32_t>() : 0);
}

static void week_format_func(duckdb::DataChunk &args,
                             duckdb::ExpressionState &state,
                             duckdb::Vector &result)
{
  const auto &data= state.expr.Cast<duckdb::BoundFunctionExpression>()
                        .BindInfo()
                        ->Cast<WeekFormatBindData>();
  result.Reference(duckdb::Value::INTEGER(data.format),
                   duckdb::count_t(args.size()));
}

static void register_week_format(duckdb::Catalog &catalog,
                                 duckdb::CatalogTransaction transaction)
{
  duckdb::ScalarFunction function("mariadb_week_format", {},
                                  duckdb::LogicalType::INTEGER,
                                  week_format_func, bind_week_format);
  function.SetStability(duckdb::FunctionStability::CONSISTENT_WITHIN_QUERY);
  duckdb::CreateScalarFunctionInfo info(std::move(function));
  info.on_conflict= duckdb::OnCreateConflict::REPLACE_ON_CONFLICT;
  catalog.CreateFunction(transaction, info);
}

static void copy_aggregate(duckdb::Catalog &catalog,
                           duckdb::CatalogTransaction transaction,
                           const char *from, const char *to)
{
  auto &schema= catalog.GetSchema(transaction, duckdb::Identifier(DEFAULT_SCHEMA));
  auto entry= schema.GetEntry(transaction,
                              duckdb::CatalogType::AGGREGATE_FUNCTION_ENTRY,
                              duckdb::Identifier(from));
  if (!entry)
    throw duckdb::InternalException("function %s is missing", from);
  duckdb::AggregateFunctionSet set{duckdb::Identifier(to)};
  for (auto &function :
       entry->Cast<duckdb::AggregateFunctionCatalogEntry>().functions.functions)
    set.AddFunction(function);
  duckdb::CreateAggregateFunctionInfo info(std::move(set));
  info.on_conflict= duckdb::OnCreateConflict::REPLACE_ON_CONFLICT;
  catalog.CreateFunction(transaction, info);
}

static void register_length_functions(duckdb::Catalog &catalog,
                                      duckdb::CatalogTransaction transaction)
{
  /* octet_length(VARCHAR) -> BIGINT */
  {
    duckdb::ScalarFunctionSet set("octet_length");
    set.AddFunction(duckdb::ScalarFunction(
        {duckdb::LogicalType::VARCHAR}, duckdb::LogicalType::BIGINT,
        octet_length_varchar_func));
    duckdb::CreateScalarFunctionInfo info(std::move(set));
    info.on_conflict= duckdb::OnCreateConflict::ALTER_ON_CONFLICT;
    catalog.CreateFunction(transaction, info);
  }

  /* length(VARCHAR) -> BIGINT (byte count, replaces DuckDB char count) */
  /* length(BLOB) -> BIGINT */
  {
    duckdb::ScalarFunctionSet set("length");
    set.AddFunction(duckdb::ScalarFunction(
        {duckdb::LogicalType::VARCHAR}, duckdb::LogicalType::BIGINT,
        length_varchar_byte_func));
    set.AddFunction(duckdb::ScalarFunction(
        {duckdb::LogicalType::BLOB}, duckdb::LogicalType::BIGINT,
        length_blob_func));
    duckdb::CreateScalarFunctionInfo info(std::move(set));
    info.on_conflict= duckdb::OnCreateConflict::ALTER_ON_CONFLICT;
    catalog.CreateFunction(transaction, info);
  }

  /* ascii(VARCHAR) -> INTEGER (first byte, replaces DuckDB codepoint) */
  {
    duckdb::ScalarFunctionSet set("ascii");
    set.AddFunction(duckdb::ScalarFunction(
        {duckdb::LogicalType::VARCHAR}, duckdb::LogicalType::INTEGER,
        ascii_byte_func));
    duckdb::CreateScalarFunctionInfo info(std::move(set));
    info.on_conflict= duckdb::OnCreateConflict::ALTER_ON_CONFLICT;
    catalog.CreateFunction(transaction, info);
  }

  /* ord(VARCHAR) -> BIGINT (multibyte byte-value, replaces DuckDB codepoint) */
  {
    duckdb::ScalarFunctionSet set("ord");
    set.AddFunction(duckdb::ScalarFunction(
        {duckdb::LogicalType::VARCHAR}, duckdb::LogicalType::BIGINT,
        ord_byte_func));
    duckdb::CreateScalarFunctionInfo info(std::move(set));
    info.on_conflict= duckdb::OnCreateConflict::ALTER_ON_CONFLICT;
    catalog.CreateFunction(transaction, info);
  }

  /* json_contains(VARCHAR, VARCHAR, VARCHAR) -> BOOLEAN -- 3-arg */
  {
    duckdb::ScalarFunctionSet set("json_contains");
    set.AddFunction(duckdb::ScalarFunction(
        {duckdb::LogicalType::VARCHAR, duckdb::LogicalType::VARCHAR,
         duckdb::LogicalType::VARCHAR},
        duckdb::LogicalType::BOOLEAN, json_contains_3arg_func));
    set.SetFallible();
    duckdb::CreateScalarFunctionInfo info(std::move(set));
    info.on_conflict= duckdb::OnCreateConflict::ALTER_ON_CONFLICT;
    catalog.CreateFunction(transaction, info);
  }
}

static void register_hex_function(duckdb::Catalog &catalog,
                                  duckdb::CatalogTransaction transaction)
{
  /* hex() -- full overloads */
  {
    using namespace duckdb;
    ScalarFunctionSet set("hex");
    set.AddFunction(ScalarFunction(
        {LogicalType::VARCHAR}, LogicalType::VARCHAR,
        ToHexFunction<string_t, HexStrOperator>));
    set.AddFunction(ScalarFunction(
        {LogicalType::BLOB}, LogicalType::VARCHAR,
        ToHexFunction<string_t, HexStrOperator>));
    set.AddFunction(ScalarFunction(
        {LogicalType::BIGINT}, LogicalType::VARCHAR,
        ToHexFunction<int64_t, HexIntegralOperator>));
    set.AddFunction(ScalarFunction(
        {LogicalType::UBIGINT}, LogicalType::VARCHAR,
        ToHexFunction<uint64_t, HexIntegralOperator>));
    set.AddFunction(ScalarFunction(
        {LogicalType::HUGEINT}, LogicalType::VARCHAR,
        ToHexFunction<hugeint_t, HexHugeIntOperator>));
    set.AddFunction(ScalarFunction(
        {LogicalType::UHUGEINT}, LogicalType::VARCHAR,
        ToHexFunction<uhugeint_t, HexUhugeIntOperator>));
    set.AddFunction(ScalarFunction(
        {LogicalType::DOUBLE}, LogicalType::VARCHAR,
        ToHexFunction<double, HexFloatOperator>));
    set.AddFunction(ScalarFunction(
        {LogicalType::FLOAT}, LogicalType::VARCHAR,
        ToHexFunction<float, HexFloatOperator>));
    CreateScalarFunctionInfo info(std::move(set));
    info.on_conflict= OnCreateConflict::ALTER_ON_CONFLICT;
    catalog.CreateFunction(transaction, info);
  }
}

static void register_oct_function(duckdb::Catalog &catalog,
                                  duckdb::CatalogTransaction transaction)
{
  /* oct() -- full overloads */
  {
    using namespace duckdb;
    ScalarFunctionSet set("oct");
    set.AddFunction(ScalarFunction(
        {LogicalType::VARCHAR}, LogicalType::VARCHAR,
        ToOctFunction<string_t, OctStrOperator>));
    set.AddFunction(ScalarFunction(
        {LogicalType::BLOB}, LogicalType::VARCHAR,
        ToOctFunction<string_t, OctStrOperator>));
    set.AddFunction(ScalarFunction(
        {LogicalType::BIGINT}, LogicalType::VARCHAR,
        ToOctFunction<int64_t, OctIntegralOperator>));
    set.AddFunction(ScalarFunction(
        {LogicalType::UBIGINT}, LogicalType::VARCHAR,
        ToOctFunction<uint64_t, OctIntegralOperator>));
    set.AddFunction(ScalarFunction(
        {LogicalType::HUGEINT}, LogicalType::VARCHAR,
        ToOctFunction<hugeint_t, OctHugeIntOperator>));
    set.AddFunction(ScalarFunction(
        {LogicalType::UHUGEINT}, LogicalType::VARCHAR,
        ToOctFunction<uhugeint_t, OctUhugeIntOperator>));
    set.AddFunction(ScalarFunction(
        {LogicalType::DOUBLE}, LogicalType::VARCHAR,
        ToOctFunction<double, OctFloatOperator>));
    set.AddFunction(ScalarFunction(
        {LogicalType::FLOAT}, LogicalType::VARCHAR,
        ToOctFunction<float, OctFloatOperator>));
    CreateScalarFunctionInfo info(std::move(set));
    info.on_conflict= OnCreateConflict::ALTER_ON_CONFLICT;
    catalog.CreateFunction(transaction, info);
  }
}

static void register_bin_function(duckdb::Catalog &catalog,
                                  duckdb::CatalogTransaction transaction)
{
  /* bin() -- full overloads */
  {
    using namespace duckdb;
    ScalarFunctionSet set("bin");
    set.AddFunction(ScalarFunction(
        {LogicalType::VARCHAR}, LogicalType::VARCHAR,
        ToBinaryFunction<string_t, BinaryStrOperator>));
    set.AddFunction(ScalarFunction(
        {LogicalType::BIGINT}, LogicalType::VARCHAR,
        ToBinaryFunction<int64_t, BinaryIntegralOperator>));
    set.AddFunction(ScalarFunction(
        {LogicalType::UBIGINT}, LogicalType::VARCHAR,
        ToBinaryFunction<uint64_t, BinaryIntegralOperator>));
    set.AddFunction(ScalarFunction(
        {LogicalType::HUGEINT}, LogicalType::VARCHAR,
        ToBinaryFunction<hugeint_t, BinaryHugeIntOperator>));
    set.AddFunction(ScalarFunction(
        {LogicalType::UHUGEINT}, LogicalType::VARCHAR,
        ToBinaryFunction<uhugeint_t, BinaryUhugeIntOperator>));
    set.AddFunction(ScalarFunction(
        {LogicalType::DOUBLE}, LogicalType::VARCHAR,
        ToBinaryFunction<double, BinaryFloatOperator>));
    set.AddFunction(ScalarFunction(
        {LogicalType::FLOAT}, LogicalType::VARCHAR,
        ToBinaryFunction<float, BinaryFloatOperator>));
    CreateScalarFunctionInfo info(std::move(set));
    info.on_conflict= OnCreateConflict::ALTER_ON_CONFLICT;
    catalog.CreateFunction(transaction, info);
  }
}

static void register_locate_functions(duckdb::Catalog &catalog,
                                      duckdb::CatalogTransaction transaction)
{
  /* locate(VARCHAR, VARCHAR) -> BIGINT  (2-arg) */
  /* locate(VARCHAR, VARCHAR, BIGINT) -> BIGINT  (3-arg) */
  {
    duckdb::ScalarFunctionSet set("locate");
    set.AddFunction(duckdb::ScalarFunction(
        {duckdb::LogicalType::VARCHAR, duckdb::LogicalType::VARCHAR},
        duckdb::LogicalType::BIGINT, locate_2arg_func<locate>, bind_locate));
    set.AddFunction(duckdb::ScalarFunction(
        {duckdb::LogicalType::VARCHAR, duckdb::LogicalType::VARCHAR,
         duckdb::LogicalType::BIGINT},
        duckdb::LogicalType::BIGINT, locate_3arg_func<locate>, bind_locate));
    duckdb::CreateScalarFunctionInfo info(std::move(set));
    info.on_conflict= duckdb::OnCreateConflict::ALTER_ON_CONFLICT;
    catalog.CreateFunction(transaction, info);
  }
}

static void register_regexp_functions(duckdb::Catalog &catalog,
                                      duckdb::CatalogTransaction transaction)
{
  auto add= [&](duckdb::ScalarFunction function) {
    duckdb::ScalarFunctionSet set(function.GetName());
    set.AddFunction(std::move(function));
    set.SetFallible();
    duckdb::CreateScalarFunctionInfo info(std::move(set));
    info.on_conflict= duckdb::OnCreateConflict::ALTER_ON_CONFLICT;
    catalog.CreateFunction(transaction, info);
  };
  /* The position of the first match, from 1; 0 if there is none */
  add(duckdb::ScalarFunction(
      "regexp_instr",
      {duckdb::LogicalType::VARCHAR, duckdb::LogicalType::VARCHAR},
      duckdb::LogicalType::INTEGER, regexp_instr_func, regexp_find_bind,
      nullptr, duckdb::RegexInitLocalState));
  /* The first match, or an empty string */
  add(duckdb::ScalarFunction(
      "regexp_substr",
      {duckdb::LogicalType::VARCHAR, duckdb::LogicalType::VARCHAR},
      duckdb::LogicalType::VARCHAR, regexp_substr_func, regexp_find_bind,
      nullptr, duckdb::RegexInitLocalState));

  /* regexp_replace(VARCHAR, VARCHAR, VARCHAR) → VARCHAR
     Global (replace-all) MariaDB semantics with bind-time pattern
     compilation for constant patterns.  See regexp_replace_global_func. */
  {
    duckdb::ScalarFunctionSet set("regexp_replace");
    set.AddFunction(duckdb::ScalarFunction(
        {duckdb::LogicalType::VARCHAR, duckdb::LogicalType::VARCHAR,
         duckdb::LogicalType::VARCHAR},
        duckdb::LogicalType::VARCHAR, regexp_replace_global_func,
        regexp_replace_bind, nullptr, duckdb::RegexInitLocalState));
    set.SetFallible();
    duckdb::CreateScalarFunctionInfo info(std::move(set));
    info.on_conflict= duckdb::OnCreateConflict::ALTER_ON_CONFLICT;
    catalog.CreateFunction(transaction, info);
  }

}

static bool read_json_code_unit(const char *data, size_t end, size_t position,
                                uint32_t &unit)
{
  if (position + 5 > end || data[position] != 'u')
    return false;
  unit= 0;
  for (size_t i= position + 1; i < position + 5; i++)
  {
    const char c= data[i];
    const int digit= c >= '0' && c <= '9'   ? c - '0'
                     : c >= 'a' && c <= 'f' ? c - 'a' + 10
                     : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                            : -1;
    if (digit < 0)
      return false;
    unit= unit * 16 + digit;
  }
  return true;
}

/* data[i] is the u of an escaped character, which can take two of them */
static void append_json_code_point(const char *data, size_t end, size_t &i,
                                   std::string &out)
{
  uint32_t code, low;
  if (!read_json_code_unit(data, end, i, code))
  {
    out+= "\\u";
    return;
  }
  i+= 4;
  if (code >= 0xD800 && code < 0xDC00 && i + 1 < end && data[i + 1] == '\\' &&
      read_json_code_unit(data, end, i + 2, low) && low >= 0xDC00 &&
      low < 0xE000)
  {
    code= 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
    i+= 6;
  }
  if (code >= 0xD800 && code < 0xE000)
    code= '?';
  int size= 0;
  char utf8[4];
  duckdb::Utf8Proc::CodepointToUtf8(code, size, utf8);
  out.append(utf8, size);
}

static void register_json_unquote_function(duckdb::Catalog &catalog,
                                           duckdb::CatalogTransaction transaction)
{
  /* json_unquote(VARCHAR) → VARCHAR
     Removes JSON quotes and unescapes. Simple implementation. */
  {
    duckdb::ScalarFunctionSet set("json_unquote");
    set.AddFunction(duckdb::ScalarFunction(
        {duckdb::LogicalType::VARCHAR}, duckdb::LogicalType::VARCHAR,
        [](duckdb::DataChunk &args, duckdb::ExpressionState &,
           duckdb::Vector &result) {
          duckdb::UnaryExecutor::Execute<duckdb::string_t, duckdb::string_t>(
              args.data[0], result, args.size(),
              [&](duckdb::string_t input) -> duckdb::string_t {
                auto data= input.GetData();
                auto size= input.GetSize();
                /* If not quoted, return as-is */
                if (size < 2 || data[0] != '"' || data[size - 1] != '"')
                  return input;
                /* Strip quotes and unescape */
                std::string out;
                out.reserve(size);
                for (size_t i= 1; i < size - 1; i++)
                {
                  if (data[i] == '\\' && i + 1 < size - 1)
                  {
                    i++;
                    switch (data[i])
                    {
                    case '"':  out+= '"'; break;
                    case '\\': out+= '\\'; break;
                    case '/':  out+= '/'; break;
                    case 'b':  out+= '\b'; break;
                    case 'f':  out+= '\f'; break;
                    case 'n':  out+= '\n'; break;
                    case 'r':  out+= '\r'; break;
                    case 't':  out+= '\t'; break;
                    case 'u':  append_json_code_point(data, size - 1, i, out); break;
                    default:   out+= '\\'; out+= data[i]; break;
                    }
                  }
                  else
                    out+= data[i];
                }
                return duckdb::StringVector::AddString(result, out);
              });
        }));
    set.SetFallible();
    duckdb::CreateScalarFunctionInfo info(std::move(set));
    info.on_conflict= duckdb::OnCreateConflict::ALTER_ON_CONFLICT;
    catalog.CreateFunction(transaction, info);
  }
}

static duckdb::dtime_t limited_time(int64_t us)
{
  const int64_t limit=
      us % 1000000 ? max_mariadb_time_us : max_mariadb_time_us / 1000000 * 1000000;
  return duckdb::dtime_t(std::min(std::max(us, -limit), limit));
}

static void mariadb_time_from_micros_func(duckdb::DataChunk &args,
                                          duckdb::ExpressionState &,
                                          duckdb::Vector &result)
{
  duckdb::UnaryExecutor::Execute<int64_t, duckdb::dtime_t>(
      args.data[0], result, args.size(),
      [](int64_t micros) { return limited_time(micros); });
}

template <class TIME, int64_t UNIT, int64_t COUNT>
static void time_part_func(duckdb::DataChunk &args, duckdb::ExpressionState &,
                           duckdb::Vector &result)
{
  duckdb::UnaryExecutor::Execute<TIME, int64_t>(
      args.data[0], result, args.size(), [](TIME time) {
        int64_t us= time.value;
        if (std::is_same<TIME, duckdb::dtime_t>::value)
          us= std::abs(us);
        else if (us < 0)
          us= 1000000 - -(us % 1000000);
        return us / UNIT % COUNT;
      });
}

static void register_time_arith_functions(duckdb::Catalog &catalog,
                                          duckdb::CatalogTransaction transaction)
{
  {
    duckdb::ScalarFunctionSet set("mariadb_time");
    set.AddFunction(duckdb::ScalarFunction(
        {duckdb::LogicalType::BIGINT}, duckdb::LogicalType::TIME,
        mariadb_time_from_micros_func));
    set.SetFallible();
    duckdb::CreateScalarFunctionInfo info(std::move(set));
    info.on_conflict= duckdb::OnCreateConflict::ALTER_ON_CONFLICT;
    catalog.CreateFunction(transaction, info);
  }

  /* The parts of a negative TIME are positive, MICROSECOND leaves out seconds */
  auto add_part= [&](const char *name, const duckdb::LogicalType &type,
                     duckdb::scalar_function_t function) {
    duckdb::ScalarFunctionSet set{duckdb::Identifier(name)};
    set.AddFunction(duckdb::ScalarFunction({type}, duckdb::LogicalType::BIGINT,
                                           std::move(function)));
    duckdb::CreateScalarFunctionInfo info(std::move(set));
    info.on_conflict= duckdb::OnCreateConflict::ALTER_ON_CONFLICT;
    catalog.CreateFunction(transaction, info);
  };
  using duckdb::LogicalType;
  add_part("hour", LogicalType::TIME,
           time_part_func<duckdb::dtime_t, 3600000000LL, INT64_MAX>);
  add_part("minute", LogicalType::TIME,
           time_part_func<duckdb::dtime_t, 60000000, 60>);
  add_part("second", LogicalType::TIME,
           time_part_func<duckdb::dtime_t, 1000000, 60>);
  add_part("microsecond", LogicalType::TIME,
           time_part_func<duckdb::dtime_t, 1, 1000000>);
  add_part("microsecond", LogicalType::TIMESTAMP,
           time_part_func<duckdb::timestamp_t, 1, 1000000>);
  add_part("microsecond", LogicalType::TIMESTAMP_TZ,
           time_part_func<duckdb::timestamp_tz_t, 1, 1000000>);

  /* addtime(TIMESTAMP/TIME, VARCHAR) → TIMESTAMP/TIME */
  {
    duckdb::ScalarFunctionSet set("addtime");
    set.AddFunction(duckdb::ScalarFunction(
        {duckdb::LogicalType::TIMESTAMP, duckdb::LogicalType::VARCHAR},
        duckdb::LogicalType::TIMESTAMP, addtime_func));
    set.AddFunction(duckdb::ScalarFunction(
        {duckdb::LogicalType::TIME, duckdb::LogicalType::VARCHAR},
        duckdb::LogicalType::TIME,
        [](duckdb::DataChunk &args, duckdb::ExpressionState &,
           duckdb::Vector &result) {
          duckdb::BinaryExecutor::Execute<duckdb::dtime_t, duckdb::string_t,
                                          duckdb::dtime_t>(
              args.data[0], args.data[1], result, args.size(),
              [](duckdb::dtime_t t, duckdb::string_t s) -> duckdb::dtime_t {
                int64_t us= parse_mariadb_interval_us(s.GetData(),
                                                      s.GetSize());
                return limited_time(t.value + us);
              });
        }));
    set.SetFallible();
    duckdb::CreateScalarFunctionInfo info(std::move(set));
    info.on_conflict= duckdb::OnCreateConflict::ALTER_ON_CONFLICT;
    catalog.CreateFunction(transaction, info);
  }

  /* subtime(TIMESTAMP/TIME, VARCHAR) → TIMESTAMP/TIME */
  {
    duckdb::ScalarFunctionSet set("subtime");
    set.AddFunction(duckdb::ScalarFunction(
        {duckdb::LogicalType::TIMESTAMP, duckdb::LogicalType::VARCHAR},
        duckdb::LogicalType::TIMESTAMP, subtime_func));
    set.AddFunction(duckdb::ScalarFunction(
        {duckdb::LogicalType::TIME, duckdb::LogicalType::VARCHAR},
        duckdb::LogicalType::TIME,
        [](duckdb::DataChunk &args, duckdb::ExpressionState &,
           duckdb::Vector &result) {
          duckdb::BinaryExecutor::Execute<duckdb::dtime_t, duckdb::string_t,
                                          duckdb::dtime_t>(
              args.data[0], args.data[1], result, args.size(),
              [](duckdb::dtime_t t, duckdb::string_t s) -> duckdb::dtime_t {
                int64_t us= parse_mariadb_interval_us(s.GetData(),
                                                      s.GetSize());
                return limited_time(t.value - us);
              });
        }));
    set.SetFallible();
    duckdb::CreateScalarFunctionInfo info(std::move(set));
    info.on_conflict= duckdb::OnCreateConflict::ALTER_ON_CONFLICT;
    catalog.CreateFunction(transaction, info);
  }
}

static void register_trim_functions(duckdb::Catalog &catalog,
                                    duckdb::CatalogTransaction transaction)
{
  /* rtrim(VARCHAR, VARCHAR) — substring semantics (MariaDB TRIM) */
  {
    duckdb::ScalarFunctionSet set("rtrim");
    set.AddFunction(duckdb::ScalarFunction(
        {duckdb::LogicalType::VARCHAR, duckdb::LogicalType::VARCHAR},
        duckdb::LogicalType::VARCHAR, rtrim_substr_func));
    duckdb::CreateScalarFunctionInfo info(std::move(set));
    info.on_conflict= duckdb::OnCreateConflict::ALTER_ON_CONFLICT;
    catalog.CreateFunction(transaction, info);
  }

  /* ltrim(VARCHAR, VARCHAR) — substring semantics (MariaDB TRIM) */
  {
    duckdb::ScalarFunctionSet set("ltrim");
    set.AddFunction(duckdb::ScalarFunction(
        {duckdb::LogicalType::VARCHAR, duckdb::LogicalType::VARCHAR},
        duckdb::LogicalType::VARCHAR, ltrim_substr_func));
    duckdb::CreateScalarFunctionInfo info(std::move(set));
    info.on_conflict= duckdb::OnCreateConflict::ALTER_ON_CONFLICT;
    catalog.CreateFunction(transaction, info);
  }
}

static void register_week_functions(duckdb::Catalog &catalog,
                                    duckdb::CatalogTransaction transaction)
{
  /* week(DATE/TIMESTAMP, INTEGER) -> BIGINT (MariaDB mode arg) */
  {
    duckdb::ScalarFunctionSet set("week");
    set.AddFunction(duckdb::ScalarFunction(
        {duckdb::LogicalType::DATE, duckdb::LogicalType::INTEGER},
        duckdb::LogicalType::BIGINT, week_2arg_date_func));
    set.AddFunction(duckdb::ScalarFunction(
        {duckdb::LogicalType::TIMESTAMP, duckdb::LogicalType::INTEGER},
        duckdb::LogicalType::BIGINT, week_2arg_ts_func));
    set.SetFallible();
    duckdb::CreateScalarFunctionInfo info(std::move(set));
    info.on_conflict= duckdb::OnCreateConflict::ALTER_ON_CONFLICT;
    catalog.CreateFunction(transaction, info);
  }

  /* yearweek(DATE/TIMESTAMP, INTEGER) -> BIGINT (MariaDB mode arg) */
  {
    duckdb::ScalarFunctionSet set("yearweek");
    set.AddFunction(duckdb::ScalarFunction(
        {duckdb::LogicalType::DATE, duckdb::LogicalType::INTEGER},
        duckdb::LogicalType::BIGINT, yearweek_2arg_date_func));
    set.AddFunction(duckdb::ScalarFunction(
        {duckdb::LogicalType::TIMESTAMP, duckdb::LogicalType::INTEGER},
        duckdb::LogicalType::BIGINT, yearweek_2arg_ts_func));
    set.SetFallible();
    duckdb::CreateScalarFunctionInfo info(std::move(set));
    info.on_conflict= duckdb::OnCreateConflict::ALTER_ON_CONFLICT;
    catalog.CreateFunction(transaction, info);
  }

  /* to_days(DATE/VARCHAR) -> BIGINT (MariaDB day number since year 0) */
  {
    duckdb::ScalarFunctionSet set("to_days");
    set.AddFunction(duckdb::ScalarFunction(
        {duckdb::LogicalType::DATE}, duckdb::LogicalType::BIGINT,
        to_days_date_func));
    set.AddFunction(duckdb::ScalarFunction(
        {duckdb::LogicalType::VARCHAR}, duckdb::LogicalType::BIGINT,
        to_days_varchar_func));
    set.SetFallible();
    duckdb::CreateScalarFunctionInfo info(std::move(set));
    info.on_conflict= duckdb::OnCreateConflict::ALTER_ON_CONFLICT;
    catalog.CreateFunction(transaction, info);
  }
}

static void register_dow_functions(duckdb::Catalog &catalog,
                                   duckdb::CatalogTransaction transaction)
{
  /* dayofweek(DATE/TIMESTAMP) -> BIGINT (MariaDB 1=Sunday..7=Saturday) */
  {
    duckdb::ScalarFunctionSet set("dayofweek");
    set.AddFunction(duckdb::ScalarFunction(
        {duckdb::LogicalType::DATE}, duckdb::LogicalType::BIGINT,
        dayofweek_date_func));
    set.AddFunction(duckdb::ScalarFunction(
        {duckdb::LogicalType::TIMESTAMP}, duckdb::LogicalType::BIGINT,
        dayofweek_ts_func));
    set.SetFallible();
    duckdb::CreateScalarFunctionInfo info(std::move(set));
    info.on_conflict= duckdb::OnCreateConflict::ALTER_ON_CONFLICT;
    catalog.CreateFunction(transaction, info);
  }

  /* weekday(DATE/TIMESTAMP) -> BIGINT (MariaDB 0=Monday..6=Sunday) */
  {
    duckdb::ScalarFunctionSet set("weekday");
    set.AddFunction(duckdb::ScalarFunction(
        {duckdb::LogicalType::DATE}, duckdb::LogicalType::BIGINT,
        weekday_date_func));
    set.AddFunction(duckdb::ScalarFunction(
        {duckdb::LogicalType::TIMESTAMP}, duckdb::LogicalType::BIGINT,
        weekday_ts_func));
    set.SetFallible();
    duckdb::CreateScalarFunctionInfo info(std::move(set));
    info.on_conflict= duckdb::OnCreateConflict::ALTER_ON_CONFLICT;
    catalog.CreateFunction(transaction, info);
  }
}

std::string collation_key(const char *text, size_t length,
                          const std::string &collation)
{
  std::string key(text, length);
  if (collation == COLLATION_NOCASE_NOACCENT)
  {
    auto stripped= utf8proc_remove_accents(
        reinterpret_cast<const utf8proc_uint8_t *>(key.data()),
        (utf8proc_ssize_t) key.size());
    if (stripped)
    {
      key= reinterpret_cast<const char *>(stripped);
      free(stripped);
    }
  }
  if (collation != COLLATION_NOCASE && collation != COLLATION_NOCASE_NOACCENT)
    return key;
  std::string lower(duckdb::LowerLength(key.data(), key.size()), 0);
  duckdb::LowerCase(key.data(), key.size(), lower.data());
  return lower;
}

void register_mariadb_compat_functions(duckdb::DatabaseInstance &db)
{
  auto &catalog= duckdb::Catalog::GetSystemCatalog(db);
  auto transaction= duckdb::CatalogTransaction::GetSystemTransaction(db);

  register_concat_function(catalog, transaction);
  register_least_greatest<0>(catalog, transaction, "least");
  register_least_greatest<1>(catalog, transaction, "greatest");
  register_math_functions(catalog, transaction);
  register_week_format(catalog, transaction);
  copy_aggregate(catalog, transaction, "stddev_pop", "std");
  copy_aggregate(catalog, transaction, "stddev_pop", "stddev");
  copy_aggregate(catalog, transaction, "var_pop", "variance");
  register_length_functions(catalog, transaction);
  register_hex_function(catalog, transaction);
  register_oct_function(catalog, transaction);
  register_bin_function(catalog, transaction);
  register_locate_functions(catalog, transaction);
  register_substring_index_function(catalog, transaction);
  register_regexp_functions(catalog, transaction);
  register_json_unquote_function(catalog, transaction);
  register_time_arith_functions(catalog, transaction);
  register_trim_functions(catalog, transaction);
  register_week_functions(catalog, transaction);
  register_dow_functions(catalog, transaction);
  register_mariadb_datetime_function(catalog, transaction);
  register_str_to_date_rand_functions(catalog, transaction);
  register_date_number_arith_functions(catalog, transaction);
  register_mariadb_dialect_functions(db);
  register_mariadb_rounding(db);
  register_mariadb_checks(db);
  register_mariadb_json_functions(db);
  register_mariadb_integer_functions(db);
  register_mariadb_enum_functions(db);
  register_mariadb_collation_functions(db);
  register_mariadb_date_functions(db);

  sql_print_information(
      "DuckDB: registered MariaDB-compatible function overloads "
      "(concat, least, greatest, octet_length, length, ascii, ord, hex, oct, "
      "bin, locate, sqrt, ln, log, log2, log10, std, stddev, variance, "
      "rtrim, ltrim, regexp_instr, regexp_replace, regexp_substr, "
      "json_unquote, json_contains, week, yearweek, to_days, dayofweek, "
      "weekday, mariadb_datetime, str_to_date, rand, date +/- number)");
}

} /* namespace myduck */
