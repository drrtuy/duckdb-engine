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
#include "m_ctype.h"
#include "my_sys.h"

#include "duckdb_mariadb_collation.h"
#include "cross_engine_scan.h"
#include "mariadb_dialect.h"
#include "mariadb_statement.h"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/common/crypto/md5.hpp"
#include "duckdb/common/types/hash.hpp"
#include "duckdb/common/vector_operations/generic_executor.hpp"
#include "duckdb/common/vector_operations/binary_executor.hpp"
#include "duckdb/common/vector_operations/ternary_executor.hpp"
#include "duckdb/common/vector_operations/unary_executor.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/function/function_binder.hpp"
#include "duckdb/function/scalar/string_functions.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/parser/parsed_data/create_aggregate_function_info.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/expression/bound_window_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"

#include <algorithm>
#include <charconv>
#include <map>
#include <memory>
#include <atomic>
#include <mutex>
#include <optional>
#include <string_view>

namespace myduck
{

/* strnxfrm() returns a length, or a struct with it */
template <typename Result> static size_t weights_length(const Result &result)
{
  if constexpr (std::is_integral_v<Result>)
    return result;
  else
    return result.m_result_length;
}

using duckdb::Expression;
using duckdb::LogicalOperator;
using duckdb::LogicalType;
using ExprPtr= duckdb::unique_ptr<Expression>;
using Collation= CHARSET_INFO *;

static const char *const WEIGHTS= "mariadb_weights";
static const char *const TEXT_KEY= "mariadb_text_key";
static const char *const EQUAL_KEY= "mariadb_equal_key";
static const char *const LIKE= "mariadb_like";
static const char *const LOCATE= "mariadb_locate";

/* ----------------------------------------------------------------
   Functions
   ---------------------------------------------------------------- */

bool is_utf8(Collation collation)
{
  return collation->state & MY_CS_UNICODE && collation->mbminlen == 1;
}

/* DuckDB has all text in utf8mb4, a collation of latin1 takes latin1 */
static duckdb::string_t in_charset(Collation collation, duckdb::string_t text,
                                   std::string &buffer)
{
  if (is_utf8(collation))
    return text;
  uint errors;
  buffer.resize(text.GetSize() * collation->mbmaxlen + 1);
  const size_t size=
      my_convert(&buffer[0], buffer.size(), collation, text.GetData(),
                 text.GetSize(), &my_charset_utf8mb4_bin, &errors);
  return duckdb::string_t(buffer.data(), (uint32_t) size);
}

/*
  The weights of ASCII characters in one level of a collation, if those of a
  text are the ones of its characters: 'ch' is one letter in Czech
*/
struct AsciiWeights
{
  static constexpr uchar FIRST= ' ', LAST= '~';
  static constexpr size_t MAX_LENGTH= 6;

  explicit AsciiWeights(Collation level)
  {
    auto weigh= [&](const uchar *text, uint length) {
      uchar buffer[128];
      return std::string((char *) buffer,
                         weights_length(level->strnxfrm(
                             buffer, sizeof(buffer), 64, text, length, 0)));
    };
    std::vector<std::string> all;
    for (uint c= FIRST; c <= LAST; c++)
    {
      const uchar text= (uchar) c;
      all.push_back(weigh(&text, 1));
      is_known&= all.back().size() <= MAX_LENGTH;
    }
    for (size_t a= 0; a < all.size() && is_known; a++)
      for (size_t b= 0; b < all.size() && is_known; b++)
      {
        const uchar text[]= {(uchar) (FIRST + a), (uchar) (FIRST + b)};
        is_known= weigh(text, 2) == all[a] + all[b];
      }
    for (size_t i= 0; i < all.size() && is_known; i++)
    {
      lengths[i]= (uchar) all[i].size();
      memcpy(weights[i], all[i].data(), all[i].size());
    }
  }

  bool is_known= true;
  uchar lengths[LAST - FIRST + 1]= {};
  uchar weights[LAST - FIRST + 1][MAX_LENGTH]= {};
};

/* The levels of a collation: letters, accents, case */
struct CollationLevels
{
  explicit CollationLevels(Collation collation)
  {
    for (uint order= collation->levels_for_order, level= 0; order;
         order>>= 1, level++)
      if (order & 1)
      {
        levels.push_back(*collation);
        levels.back().levels_for_order= 1U << level;
      }
    if (levels.empty())
      levels.push_back(*collation);
    std::string buffer;
    const duckdb::string_t text=
        in_charset(collation, duckdb::string_t(" ", 1), buffer);
    for (const auto &level : levels)
    {
      uchar weight[16];
      spaces.emplace_back((char *) weight,
                          weights_length(level.strnxfrm(
                              weight, sizeof(weight), 1,
                              (const uchar *) text.GetData(), text.GetSize(),
                              0)));
      if (is_utf8(collation))
        ascii.emplace_back(&level);
      has_ascii= has_ascii && !ascii.empty() && ascii.back().is_known;
    }
    if (levels.size() == 1 && has_ascii)
      find_characters();
  }

  /** Which character of ASCII a weight belongs to, for EqualKeyMaker */
  void find_characters()
  {
    characters.assign(1U << 16, 0);
    for (int c= AsciiWeights::LAST - AsciiWeights::FIRST; c >= 0; c--)
    {
      if (ascii[0].lengths[c] != 2)
      {
        characters.clear();
        return;
      }
      characters[weight_at(ascii[0].weights[c])]=
          (char) (c + AsciiWeights::FIRST);
    }
    for (int c= 0; c <= AsciiWeights::LAST - AsciiWeights::FIRST; c++)
      same[c + AsciiWeights::FIRST]= characters[weight_at(ascii[0].weights[c])];
  }
  static uint weight_at(const uchar *weight) { return weight[0] << 8 | weight[1]; }

  static const CollationLevels &of(Collation collation)
  {
    static std::mutex mutex;
    static std::map<uint, std::unique_ptr<const CollationLevels>> known;
    std::lock_guard<std::mutex> guard(mutex);
    auto &entry= known[collation->number];
    if (!entry)
      entry= std::make_unique<const CollationLevels>(collation);
    return *entry;
  }

  std::vector<charset_info_st> levels;
  /* The weight of a space in each */
  std::vector<std::string> spaces;
  std::vector<AsciiWeights> ascii;
  bool has_ascii= true;
  /* By weight, or empty: the first ASCII character that has it, or 0 */
  std::vector<char> characters;
  /* The first ASCII character with the weight of this one */
  char same[256]= {};
};

/* The number of a collation is the last argument, always a constant */
struct CollationBindData : public duckdb::FunctionData
{
  explicit CollationBindData(Collation collation)
      : collation(collation), levels(CollationLevels::of(collation))
  {
  }
  duckdb::unique_ptr<duckdb::FunctionData> Copy() const override
  {
    return duckdb::make_uniq<CollationBindData>(*this);
  }
  bool Equals(const duckdb::FunctionData &other) const override
  {
    const auto &data= other.Cast<CollationBindData>();
    return collation == data.collation && escape == data.escape;
  }

  Collation collation;
  const CollationLevels &levels;
  int escape= '\\';
};

static duckdb::unique_ptr<duckdb::FunctionData>
bind_collation(duckdb::BindScalarFunctionInput &input)
{
  const auto number=
      input.GetNonNullConstant(input.GetArguments().size() - 1)
          .GetValue<int32_t>();
  Collation collation= get_charset((uint) number, MYF(0));
  if (!collation)
    throw duckdb::InvalidInputException("unknown collation");
  return duckdb::make_uniq<CollationBindData>(collation);
}

/* LIKE has its escape character as the last argument but one */
static duckdb::unique_ptr<duckdb::FunctionData>
bind_like(duckdb::BindScalarFunctionInput &input)
{
  auto data= bind_collation(input);
  data->Cast<CollationBindData>().escape=
      input.GetNonNullConstant(2).GetValue<int32_t>();
  return data;
}

static const CollationBindData &bound_collation(duckdb::ExpressionState &state)
{
  return state.expr.Cast<duckdb::BoundFunctionExpression>()
      .BindInfo()
      ->Cast<CollationBindData>();
}

/* Appends the weights of a text to those in the buffer, and returns the end */
static size_t append_weights(Collation collation, duckdb::string_t text,
                             std::string &buffer, size_t size)
{
  while (true)
  {
    const size_t limit= buffer.size() - size;
    const size_t length= weights_length(collation->strnxfrm(
        (uchar *) &buffer[size], limit, (uint) limit,
        (const uchar *) text.GetData(), text.GetSize(), 0));
    if (length + 16 < limit)
      return size + length;
    buffer.resize(buffer.size() * 2);
  }
}

/*
  Texts have the same weights if they are equal, and the weights sort as the
  texts do. With PAD SPACE 'a' is 'a' and any number of spaces: one of them
  stays, so that 'a' sorts after 'a' and a tab, but before 'ab'.
*/
class WeightsMaker
{
public:
  explicit WeightsMaker(const CollationBindData &data)
      : m_collation(data.collation), m_levels(data.levels),
        m_pad(!(data.collation->state & MY_CS_NOPAD)), m_buffer(256, 0)
  {
  }

  duckdb::string_t make(duckdb::string_t text)
  {
    size_t length= text.GetSize();
    if (m_pad)
      while (length && text.GetData()[length - 1] == ' ')
        length--;
    size_t size= 0;
    if (m_levels.has_ascii &&
        is_printable_ascii(text.GetData(), length))
    {
      const size_t limit=
          (length + 1) * AsciiWeights::MAX_LENGTH * m_levels.levels.size() + 16;
      if (m_buffer.size() < limit)
        m_buffer.resize(limit);
      for (size_t level= 0; level < m_levels.levels.size(); level++)
      {
        const auto &ascii= m_levels.ascii[level];
        const size_t begin= size;
        for (size_t i= 0; i < length; i++)
        {
          const uchar c= (uchar) text.GetData()[i] - AsciiWeights::FIRST;
          memcpy(&m_buffer[size], ascii.weights[c], AsciiWeights::MAX_LENGTH);
          size+= ascii.lengths[c];
        }
        size= end_level(level, begin, size);
      }
      return result(size);
    }
    const duckdb::string_t source= in_charset(
        m_collation, duckdb::string_t(text.GetData(), (uint32_t) length),
        m_converted);
    for (size_t level= 0; level < m_levels.levels.size(); level++)
    {
      const size_t begin= size;
      size= append_weights(&m_levels.levels[level], source, m_buffer, size);
      size= end_level(level, begin, size);
    }
    return result(size);
  }

  static bool is_printable_ascii(const char *text, size_t length)
  {
    bool printable= true;
    for (size_t i= 0; i < length; i++)
      printable&= text[i] >= (char) AsciiWeights::FIRST &&
                  text[i] <= (char) AsciiWeights::LAST;
    return printable;
  }

private:
  /*
    Without PAD SPACE that counts for the first level only, which 0 ends: it is
    less than all weights. See strnncollsp_nopad_multilevel() in MariaDB.
  */
  size_t end_level(size_t level, size_t begin, size_t size)
  {
    if (!m_pad && !level)
    {
      if (m_levels.levels.size() == 1)
        return size;
      if (m_buffer.size() < size + 2)
        m_buffer.resize(size + 64);
      m_buffer[size]= m_buffer[size + 1]= 0;
      return size + 2;
    }
    const std::string &space= m_levels.spaces[level];
    while (size >= begin + space.size() &&
           !memcmp(&m_buffer[size - space.size()], space.data(), space.size()))
      size-= space.size();
    memcpy(&m_buffer[size], space.data(), space.size());
    return size + space.size();
  }

  duckdb::string_t result(size_t size) const
  {
    return duckdb::string_t(m_buffer.data(), (uint32_t) size);
  }

  Collation m_collation;
  const CollationLevels &m_levels;
  const bool m_pad;
  std::string m_buffer, m_converted;
};

std::string weights_of_text(const charset_info_st *collation, const char *text,
                            size_t length)
{
  WeightsMaker weights((CollationBindData(collation)));
  return weights.make(duckdb::string_t(text, (uint32_t) length)).GetString();
}

/*
  A key for = only, half as long as the weights, which DuckDB copies and compares
  faster: ASCII characters in place of their weights. Other texts have a 0 and
  their weights, unless these are all those of ASCII characters, as for 'ü'.
*/
class EqualKeyMaker
{
public:
  explicit EqualKeyMaker(const CollationBindData &data)
      : m_weights(data), m_levels(data.levels),
        m_pad(!(data.collation->state & MY_CS_NOPAD))
  {
  }

  duckdb::string_t make(duckdb::string_t text)
  {
    if (m_levels.characters.empty())
      return m_weights.make(text);
    size_t size= text.GetSize();
    if (m_key.size() < size)
      m_key.resize(size);
    size_t i= 0;
    for (; i < size; i++)
    {
      m_key[i]= m_levels.same[(uchar) text.GetData()[i]];
      if (!m_key[i])
        break;
    }
    if (i != size)
    {
      const duckdb::string_t weights= m_weights.make(text);
      const auto *weight= (const uchar *) weights.GetData();
      size= weights.GetSize() / 2;
      bool is_ascii= !(weights.GetSize() % 2);
      m_key.resize(size);
      for (size_t i= 0; i < size && is_ascii; i++)
        is_ascii= (m_key[i]= m_levels.characters[CollationLevels::weight_at(
                       weight + 2 * i)]);
      if (!is_ascii)
      {
        m_key.assign(1, 0);
        m_key.append(weights.GetData(), weights.GetSize());
        return duckdb::string_t(m_key.data(), (uint32_t) m_key.size());
      }
    }
    if (m_pad)
      while (size && m_key[size - 1] == m_levels.same[' '])
        size--;
    return duckdb::string_t(m_key.data(), (uint32_t) size);
  }

private:
  WeightsMaker m_weights;
  const CollationLevels &m_levels;
  const bool m_pad;
  std::string m_key;
};

template <class Convert>
static void convert_short_text(duckdb::DataChunk &args, duckdb::Vector &result,
                               Convert convert)
{
  struct Entry
  {
    duckdb::string_t text, value;
  };
  Entry cache[64]{};
  duckdb::UnaryExecutor::Execute<duckdb::string_t, duckdb::string_t>(
      args.data[0], result, args.size(),
      [&](duckdb::string_t text) {
        if (!text.GetSize() || !text.IsInlined())
          return convert(text);
        const uint64_t key= (uint64_t(text.GetSize()) << 32) |
                            text.GetPrefixIntegerComparable();
        auto &entry= cache[duckdb::Hash(key) % std::size(cache)];
        if (entry.text != text)
          entry= {text, convert(text)};
        return entry.value;
      },
      duckdb::FunctionErrors::CANNOT_ERROR);
}

static void equal_key_func(duckdb::DataChunk &args,
                           duckdb::ExpressionState &state,
                           duckdb::Vector &result)
{
  EqualKeyMaker keys(bound_collation(state));
  convert_short_text(args, result, [&](duckdb::string_t text) {
    auto key= keys.make(text);
    return key.IsInlined() ? key
                           : duckdb::StringVector::AddStringOrBlob(result, key);
  });
}

static void weights_func(duckdb::DataChunk &args,
                         duckdb::ExpressionState &state,
                         duckdb::Vector &result)
{
  WeightsMaker weights(bound_collation(state));
  duckdb::UnaryExecutor::Execute<duckdb::string_t, duckdb::string_t>(
      args.data[0], result, args.size(),
      [&](duckdb::string_t text) {
        return duckdb::StringVector::AddStringOrBlob(result,
                                                     weights.make(text));
      },
      duckdb::FunctionErrors::CANNOT_ERROR);
}

/*
  What a unique index has: the weights, or their MD5 if that is shorter. Files
  have it, so it must stay as it is.
*/
static void text_key_func(duckdb::DataChunk &args,
                          duckdb::ExpressionState &state,
                          duckdb::Vector &result)
{
  static constexpr size_t LONGEST= duckdb::MD5Context::MD5_HASH_LENGTH_BINARY;
  WeightsMaker weights(bound_collation(state));
  duckdb::UnaryExecutor::Execute<duckdb::string_t, duckdb::string_t>(
      args.data[0], result, args.size(),
      [&](duckdb::string_t text) {
        const duckdb::string_t key= weights.make(text);
        if (key.GetSize() < LONGEST)
          return duckdb::StringVector::AddStringOrBlob(result, key);
        duckdb::MD5Context md5;
        md5.Add(key);
        duckdb::data_t digest[LONGEST];
        md5.Finish(digest);
        return duckdb::StringVector::AddStringOrBlob(
            result, (const char *) digest, LONGEST);
      },
      duckdb::FunctionErrors::CANNOT_ERROR);
}

static bool is_ascii(duckdb::string_t text)
{
  const char *data= text.GetData();
  const size_t size= text.GetSize();
  uchar bits= 0;
  for (size_t i= 0; i < size; i++)
    bits|= (uchar) data[i];
  return bits < 0x80;
}

static char lower_ascii(char c)
{
  return c >= 'A' && c <= 'Z' ? (char) (c | 32) : c;
}

/* LIKE of ASCII text without case */
static bool matches_ascii(const char *text, const char *text_end,
                          const char *pattern, const char *pattern_end,
                          int escape)
{
  const char *retry_pattern= nullptr, *retry_text= nullptr;
  while (text < text_end)
  {
    if (pattern < pattern_end && *pattern == '%')
    {
      retry_pattern= ++pattern;
      retry_text= text;
      continue;
    }
    if (pattern < pattern_end)
    {
      const bool escaped= *pattern == escape && pattern + 1 < pattern_end;
      const char wanted= pattern[escaped];
      if ((!escaped && wanted == '_') ||
          lower_ascii(wanted) == lower_ascii(*text))
      {
        pattern+= escaped + 1;
        text++;
        continue;
      }
    }
    if (!retry_pattern)
      return false;
    pattern= retry_pattern;
    text= ++retry_text;
  }
  while (pattern < pattern_end && *pattern == '%')
    pattern++;
  return pattern == pattern_end;
}

static void like_func(duckdb::DataChunk &args, duckdb::ExpressionState &state,
                      duckdb::Vector &result)
{
  const auto &data= bound_collation(state);
  Collation collation= data.collation;
  const bool by_case= compares_ascii_by_case(collation);
  std::string text_buffer, pattern_buffer;
  duckdb::BinaryExecutor::Execute<duckdb::string_t, duckdb::string_t, bool>(
      args.data[0], args.data[1], result, args.size(),
      [&](duckdb::string_t text, duckdb::string_t pattern) {
        if (by_case && is_ascii(text) && is_ascii(pattern))
          return matches_ascii(text.GetData(), text.GetData() + text.GetSize(),
                               pattern.GetData(),
                               pattern.GetData() + pattern.GetSize(),
                               data.escape);
        text= in_charset(collation, text, text_buffer);
        pattern= in_charset(collation, pattern, pattern_buffer);
        return !collation->wildcmp(text.GetData(),
                                   text.GetData() + text.GetSize(),
                                   pattern.GetData(),
                                   pattern.GetData() + pattern.GetSize(),
                                   data.escape, '_', '%');
      });
}

/* The bytes of the first characters of a text, or its size if it has less */
static size_t bytes_of(const char *text, size_t size, int64_t characters)
{
  size_t i= 0;
  for (; i < size; i++)
    if (((uchar) text[i] & 0xC0) != 0x80 && characters-- == 0)
      break;
  return i;
}

static int64_t locate(Collation collation, duckdb::string_t part,
                      duckdb::string_t text, int64_t from)
{
  if (from < 1)
    return 0;
  const size_t start= bytes_of(text.GetData(), text.GetSize(), from - 1);
  int64_t characters= 0;
  for (size_t i= 0; i < start; i++)
    characters+= ((uchar) text.GetData()[i] & 0xC0) != 0x80;
  if (characters < from - 1)
    return 0;
  if (!part.GetSize())
    return from;
  my_match_t match;
  std::string text_buffer, part_buffer;
  text= in_charset(collation,
                   duckdb::string_t(text.GetData() + start,
                                    (uint32_t) (text.GetSize() - start)),
                   text_buffer);
  part= in_charset(collation, part, part_buffer);
  if (!collation->instr(text.GetData(), text.GetSize(), part.GetData(),
                        part.GetSize(), &match, 1))
    return 0;
  return match.mb_len + from;
}

static void locate_func(duckdb::DataChunk &args, duckdb::ExpressionState &state,
                        duckdb::Vector &result)
{
  Collation collation= bound_collation(state).collation;
  duckdb::TernaryExecutor::Execute<duckdb::string_t, duckdb::string_t, int64_t,
                                   int64_t>(
      args.data[0], args.data[1], args.data[2], result, args.size(),
      [&](duckdb::string_t part, duckdb::string_t text, int64_t from) {
        return locate(collation, part, text, from);
      });
}

/* LOWER() and UPPER(), before they have a collation as well */
template <bool UPPER>
static void case_func(duckdb::DataChunk &args, duckdb::ExpressionState &state,
                      duckdb::Vector &result)
{
  Collation collation= args.ColumnCount() > 1
                           ? bound_collation(state).collation
                           : &my_charset_utf8mb4_general_ci;
  const bool by_case= is_utf8(collation) && compares_ascii_by_case(collation);
  std::string converted, buffer, back;
  uint errors;
  convert_short_text(
      args, result,
      [&](duckdb::string_t text) {
        if (by_case && is_ascii(text))
        {
          auto target= duckdb::StringVector::EmptyString(result, text.GetSize());
          char *to= target.GetDataWriteable();
          for (size_t i= 0; i < text.GetSize(); i++)
          {
            const char c= text.GetData()[i];
            to[i]= UPPER ? (c >= 'a' && c <= 'z' ? (char) (c & ~32) : c)
                         : lower_ascii(c);
          }
          target.Finalize();
          return target;
        }
        text= in_charset(collation, text, converted);
        const uint factor= UPPER ? collation->caseup_multiply()
                                 : collation->casedn_multiply();
        buffer.resize(text.GetSize() * factor + 1);
        size_t size= UPPER ? collation->caseup(text.GetData(), text.GetSize(),
                                               &buffer[0], buffer.size())
                           : collation->casedn(text.GetData(), text.GetSize(),
                                               &buffer[0], buffer.size());
        if (is_utf8(collation))
          return duckdb::StringVector::AddString(result, buffer.data(), size);
        back.resize(size * 4 + 1);
        size= my_convert(&back[0], back.size(), &my_charset_utf8mb4_bin,
                         buffer.data(), size, collation, &errors);
        return duckdb::StringVector::AddString(result, back.data(), size);
      });
}

static int64_t characters_of(duckdb::string_t text)
{
  int64_t count= 0;
  for (size_t i= 0; i < text.GetSize(); i++)
    count+= ((uchar) text.GetData()[i] & 0xC0) != 0x80;
  return count;
}

static duckdb::string_t part_of(duckdb::Vector &result, duckdb::string_t text,
                                int64_t from, int64_t length)
{
  if (from < 0)
    from+= characters_of(text) + 1;
  if (from < 1 || length < 1)
    return duckdb::string_t("", 0);
  const size_t begin= bytes_of(text.GetData(), text.GetSize(), from - 1);
  const size_t size=
      bytes_of(text.GetData() + begin, text.GetSize() - begin, length);
  return duckdb::StringVector::AddString(result, text.GetData() + begin, size);
}

static void substr_func(duckdb::DataChunk &args, duckdb::ExpressionState &,
                        duckdb::Vector &result)
{
  duckdb::TernaryExecutor::Execute<duckdb::string_t, int64_t, int64_t,
                                   duckdb::string_t>(
      args.data[0], args.data[1], args.data[2], result, args.size(),
      [&](duckdb::string_t text, int64_t from, int64_t length) {
        return part_of(result, text, from, length);
      });
}

static void reverse_func(duckdb::DataChunk &args, duckdb::ExpressionState &,
                         duckdb::Vector &result)
{
  duckdb::UnaryExecutor::Execute<duckdb::string_t, duckdb::string_t>(
      args.data[0], result, args.size(), [&](duckdb::string_t text) {
        const size_t size= text.GetSize();
        auto target= duckdb::StringVector::EmptyString(result, size);
        char *to= target.GetDataWriteable() + size;
        for (size_t i= 0; i < size;)
        {
          const size_t length= bytes_of(text.GetData() + i, size - i, 1);
          to-= length;
          memcpy(to, text.GetData() + i, length);
          i+= length;
        }
        target.Finalize();
        return target;
      });
}

static void right_func(duckdb::DataChunk &args, duckdb::ExpressionState &,
                       duckdb::Vector &result)
{
  duckdb::BinaryExecutor::Execute<duckdb::string_t, int64_t, duckdb::string_t>(
      args.data[0], args.data[1], result, args.size(),
      [&](duckdb::string_t text, int64_t length) {
        if (length < 1)
          return duckdb::string_t("", 0);
        return part_of(result, text,
                       std::max<int64_t>(characters_of(text) - length, 0) + 1,
                       length);
      });
}

static bool find_ascii_by_case(const charset_info_st *collation)
{
  bool same= true;
  for (uchar a= ' '; a < 0x7f; a++)
    for (uchar b= a; b < 0x7f; b++)
      same&= !collation->strnncollsp(&a, 1, &b, 1) ==
             (lower_ascii((char) a) == lower_ascii((char) b));
  /* 'ch' is one letter in Czech, but not 'cH' */
  auto weights= [&](const uchar *text, uint length) {
    uchar buffer[64];
    return std::string((char *) buffer,
                       weights_length(collation->strnxfrm(
                           buffer, sizeof(buffer), 32, text, length, 0)));
  };
  for (uchar a= 'a'; a <= 'z' && same && collation->levels_for_order == 1; a++)
    for (uchar b= 'a'; b <= 'z'; b++)
    {
      const uchar text[]= {a, b};
      same&= weights(text, 2) == weights(&a, 1) + weights(&b, 1);
    }
  return same;
}

/* Functions ask this in all threads, where a lock would make them wait */
bool compares_ascii_by_case(const charset_info_st *collation)
{
  enum { UNKNOWN_YET, NO, YES };
  static std::atomic<char> answers[4096];
  if (collation->number >= array_elements(answers))
    return find_ascii_by_case(collation);
  auto &answer= answers[collation->number];
  char known= answer.load(std::memory_order_relaxed);
  if (known == UNKNOWN_YET)
    answer.store(known= find_ascii_by_case(collation) ? YES : NO,
                 std::memory_order_relaxed);
  return known == YES;
}

bool compares_bytes(const charset_info_st *collation)
{
  return collation == &my_charset_bin ||
         (collation->state & MY_CS_BINSORT && is_utf8(collation));
}

/* ----------------------------------------------------------------
   Collations of a query
   ---------------------------------------------------------------- */

static thread_local const TextCollations *current_collations= nullptr;

UsedCollations::UsedCollations(const TextCollations &collations)
{
  current_collations= collations.session ? &collations : nullptr;
}

UsedCollations::~UsedCollations() { current_collations= nullptr; }

const TextCollations *used_collations() { return current_collations; }

static bool is_text(const Expression &expression)
{
  return expression.GetReturnType().id() == duckdb::LogicalTypeId::VARCHAR;
}

/* MariaDB converts latin1 to utf8mb3 and that to utf8mb4 */
static int width(Collation collation)
{
  return collation->state & MY_CS_UNICODE ? collation->mbmaxlen : 0;
}

TextOrder PlanCollations::merge(TextOrder a, TextOrder b) const
{
  if (!a.collation || !b.collation)
    return a.collation ? a : b;
  if (a.collation == &my_charset_bin || b.collation == &my_charset_bin)
    return {&my_charset_bin};
  if (a.is_weak != b.is_weak)
    return a.is_weak ? b : a;
  if (width(a.collation) != width(b.collation))
    return width(a.collation) < width(b.collation) ? b : a;
  return b.collation->state & MY_CS_BINSORT ? b : a;
}

Collation
PlanCollations::common(const std::vector<const Expression *> &operands,
                       const LogicalOperator &op) const
{
  TextOrder order;
  for (const auto *operand : operands)
    order= merge(order, find(*operand, op));
  return order.collation ? order.collation : m_collations.session;
}

TextOrder PlanCollations::find(const Expression &expression,
                               const LogicalOperator &op) const
{
  if (!is_text(expression))
    return {};
  TextOrder order;
  switch (expression.GetExpressionClass())
  {
  case duckdb::ExpressionClass::BOUND_COLUMN_REF:
    return of_column(expression.Cast<duckdb::BoundColumnRefExpression>(), op);
  case duckdb::ExpressionClass::BOUND_FUNCTION: {
    const auto &name= expression.Cast<duckdb::BoundFunctionExpression>()
                          .Function()
                          .GetName();
    for (const char *other : {MARIADB_CAST_MARKER, "mariadb_json_type", "hex", "md5", "sha1", "sha2",
                              "sha256", "to_base64", "bin", "oct", "conv"})
      if (name == duckdb::Identifier(other))
        return {m_collations.session, true};
    if (name == duckdb::Identifier("json_unquote"))
      return {&my_charset_utf8mb4_bin, true};
    break;
  }
  case duckdb::ExpressionClass::BOUND_AGGREGATE: {
    const auto &children=
        expression.Cast<duckdb::BoundAggregateExpression>().GetChildren();
    return children.empty() ? TextOrder() : find(*children[0], op);
  }
  case duckdb::ExpressionClass::BOUND_WINDOW: {
    const auto &children=
        expression.Cast<duckdb::BoundWindowExpression>().GetChildren();
    return children.empty() ? TextOrder() : find(*children[0], op);
  }
  default:
    break;
  }
  duckdb::ExpressionIterator::EnumerateChildren(
      expression, [&](const Expression &child) {
        if (child.GetReturnType().id() == duckdb::LogicalTypeId::BLOB)
          order= {&my_charset_bin};
        order= merge(order, find(child, op));
      });
  return order;
}

TextOrder PlanCollations::of_table(const duckdb::LogicalGet &get,
                                   size_t index) const
{
  const auto table= get.GetTable();
  if (!table)
    return {external_collation(get, index)};
  const auto &name= table->GetColumn(duckdb::LogicalIndex(index)).Name();
  for (const auto &column : m_collations.columns)
    if (table->schema.name == duckdb::Identifier(column.schema) &&
        table->name == duckdb::Identifier(column.table) &&
        name == duckdb::Identifier(column.column))
      return {column.collation};
  return {};
}

/* ----------------------------------------------------------------
   Keys
   ---------------------------------------------------------------- */

static const Expression *argument_of(const Expression &expression,
                                     const char *name)
{
  if (expression.GetExpressionClass() !=
      duckdb::ExpressionClass::BOUND_FUNCTION)
    return nullptr;
  const auto &function= expression.Cast<duckdb::BoundFunctionExpression>();
  return function.GetChildren().size() == 1 &&
                 function.Function().GetName() == duckdb::Identifier(name)
             ? function.GetChildren()[0].get()
             : nullptr;
}

/*
  DuckDB compares lower(strip_accents(text)), or lower(text) if accents count.
  LOWER() of the query itself has another name.
*/
const Expression &collated_text(const Expression &expression)
{
  const Expression *text= &expression;
  while (const Expression *lower= argument_of(*text, "lower"))
  {
    const Expression *accents= argument_of(*lower, "strip_accents");
    text= accents ? accents : lower;
  }
  return *text;
}

static ExprPtr call(duckdb::ClientContext &context, const char *name,
                    duckdb::vector<ExprPtr> arguments,
                    const charset_info_st *collation)
{
  arguments.push_back(duckdb::make_uniq<duckdb::BoundConstantExpression>(
      duckdb::Value::INTEGER((int32_t) collation->number)));
  duckdb::FunctionBinder binder(context);
  return binder.BindScalarFunction(duckdb::Identifier(DEFAULT_SCHEMA),
                                   duckdb::Identifier(name),
                                   std::move(arguments));
}

ExprPtr collation_key(duckdb::ClientContext &context, const Expression &text,
                      const charset_info_st *collation)
{
  duckdb::vector<ExprPtr> arguments;
  arguments.push_back(collated_text(text).Copy());
  return call(context, WEIGHTS, std::move(arguments), collation);
}

ExprPtr equal_key(duckdb::ClientContext &context, const Expression &text,
                  const charset_info_st *collation)
{
  duckdb::vector<ExprPtr> arguments;
  arguments.push_back(collated_text(text).Copy());
  return call(context, EQUAL_KEY, std::move(arguments), collation);
}

ExprPtr text_key(duckdb::ClientContext &context, const Expression &text,
                 const charset_info_st *collation)
{
  duckdb::vector<ExprPtr> arguments;
  arguments.push_back(collated_text(text).Copy());
  return call(context, TEXT_KEY, std::move(arguments), collation);
}

ExprPtr collated_case(duckdb::ClientContext &context,
                      const Expression &function,
                      const charset_info_st *collation)
{
  const auto &bound= function.Cast<duckdb::BoundFunctionExpression>();
  duckdb::vector<ExprPtr> arguments;
  arguments.push_back(bound.GetChildren()[0]->Copy());
  return call(context, bound.Function().GetName() == duckdb::Identifier(
                                                         MARIADB_LOWER)
                           ? MARIADB_LOWER
                           : MARIADB_UPPER,
              std::move(arguments), collation);
}

static const char *const LIKES[]= {"~~", "!~~", "like_escape",
                                   "not_like_escape"};

static bool is_function(const Expression &expression, const char *name)
{
  return expression.GetExpressionClass() ==
             duckdb::ExpressionClass::BOUND_FUNCTION &&
         expression.Cast<duckdb::BoundFunctionExpression>()
                 .Function()
                 .GetName() == duckdb::Identifier(name);
}

bool is_collated_function(const Expression &expression)
{
  if (is_function(expression, "locate"))
    return true;
  for (const char *like : LIKES)
    if (is_function(expression, like))
      return true;
  return false;
}

ExprPtr collated_function(duckdb::ClientContext &context,
                          const Expression &expression,
                          const charset_info_st *collation)
{
  const auto &children=
      expression.Cast<duckdb::BoundFunctionExpression>().GetChildren();
  duckdb::vector<ExprPtr> arguments;
  arguments.push_back(collated_text(*children[0]).Copy());
  arguments.push_back(collated_text(*children[1]).Copy());
  if (is_function(expression, "locate"))
  {
    arguments.push_back(
        children.size() > 2
            ? children[2]->Copy()
            : duckdb::make_uniq<duckdb::BoundConstantExpression>(
                  duckdb::Value::BIGINT(1)));
    return call(context, LOCATE, std::move(arguments), collation);
  }
  int32_t escape= '\\';
  if (children.size() > 2)
  {
    const Expression &character= collated_text(*children[2]);
    duckdb::Value value;
    if (!character.IsFoldable() ||
        !duckdb::ExpressionExecutor::TryEvaluateScalar(context, character,
                                                       value) ||
        value.IsNull() || value.ToString().size() > 1)
      return nullptr;
    const std::string text= value.ToString();
    escape= text.empty() ? -1 : (uchar) text[0];
  }
  arguments.push_back(duckdb::make_uniq<duckdb::BoundConstantExpression>(
      duckdb::Value::INTEGER(escape)));
  auto like= call(context, LIKE, std::move(arguments), collation);
  if (!is_function(expression, "!~~") &&
      !is_function(expression, "not_like_escape"))
    return like;
  auto negated= duckdb::make_uniq<duckdb::BoundOperatorExpression>(
      duckdb::ExpressionType::OPERATOR_NOT, LogicalType::BOOLEAN);
  negated->GetChildrenMutable().push_back(std::move(like));
  return negated;
}

/* ----------------------------------------------------------------
   Registration
   ---------------------------------------------------------------- */

/*
  DuckDB evaluates strip_accents('чай') while it binds a query, and the
  constant of the query is lost. An error keeps the expression as it is.
*/
static thread_local bool keeps_constants= false;

void keep_text_constants(bool keep) { keeps_constants= keep; }

bool text_constants_are_kept() { return keeps_constants; }

static void strip_accents_func(duckdb::DataChunk &args,
                               duckdb::ExpressionState &state,
                               duckdb::Vector &result)
{
  if (keeps_constants)
    duckdb::UnaryExecutor::Execute<duckdb::string_t, duckdb::string_t>(
        args.data[0], result, args.size(), [](duckdb::string_t text) {
          if (!is_ascii(text))
            throw duckdb::InvalidInputException("a constant of the query");
          return text;
        });
  duckdb::StripAccentsFun::GetFunction().GetFunctionCallback()(args, state,
                                                              result);
}

/**
  The first text of each key, in the order of the rows. Everything is in the
  arena of the aggregate: threads that free the memory of each other wait for one
  another.
*/
struct DistinctState
{
  struct Text
  {
    Text *next;
    uint32_t key_size, text_size, order_size;
    /* The text sorts by its key, which is not there twice */
    bool sorts_by_key;

    std::string_view key() const { return {bytes(), key_size}; }
    std::string_view text() const { return {bytes() + key_size, text_size}; }
    std::string_view order() const
    {
      return sorts_by_key ? key()
                          : std::string_view(bytes() + key_size + text_size,
                                             order_size);
    }

  private:
    const char *bytes() const { return reinterpret_cast<const char *>(this + 1); }
  };
  /* Most groups have few texts, which need no table of hashes */
  static constexpr size_t FEW= 8;

  Text *first, *last;
  Text **slots;
  size_t count, slot_count;
  const char *separator;
  size_t separator_size;

  bool is_new(std::string_view key) const
  {
    if (slots)
      return !*slot_of(key);
    for (const Text *text= first; text; text= text->next)
      if (text->key() == key)
        return false;
    return true;
  }

  static Text *make(std::string_view key, std::string_view text,
                    std::string_view order, bool sorts_by_key,
                    duckdb::ArenaAllocator &arena)
  {
    auto *made= reinterpret_cast<Text *>(arena.AllocateAligned(
        sizeof(Text) + key.size() + text.size() + order.size()));
    *made= {nullptr, (uint32_t) key.size(), (uint32_t) text.size(),
            (uint32_t) order.size(), sorts_by_key};
    char *to= reinterpret_cast<char *>(made + 1);
    for (const auto &part : {key, text, order})
    {
      if (!part.empty())
        memcpy(to, part.data(), part.size());
      to+= part.size();
    }
    return made;
  }

  void set_separator(std::string_view text, duckdb::ArenaAllocator &arena)
  {
    char *copy= reinterpret_cast<char *>(arena.AllocateAligned(text.size() + 1));
    memcpy(copy, text.data(), text.size());
    separator= copy;
    separator_size= text.size();
  }

  void add(Text *added, duckdb::ArenaAllocator &arena)
  {
    added->next= nullptr;
    (last ? last->next : first)= added;
    last= added;
    count++;
    if (count <= FEW)
      return;
    if (count * 2 <= slot_count)
    {
      *slot_of(added->key())= added;
      return;
    }
    slot_count= count * 4;
    slots= reinterpret_cast<Text **>(
        arena.AllocateAligned(slot_count * sizeof(Text *)));
    memset(slots, 0, slot_count * sizeof(Text *));
    for (Text *known= first; known; known= known->next)
      *slot_of(known->key())= known;
  }

private:
  /** Where a text with this key is, or a free place for it */
  Text **slot_of(std::string_view key) const
  {
    size_t slot= std::hash<std::string_view>()(key) % slot_count;
    while (slots[slot] && slots[slot]->key() != key)
      slot= (slot + 1) % slot_count;
    return slots + slot;
  }
};

struct DistinctFunction
{
  template <typename STATE> static void Initialize(STATE &state)
  {
    state= STATE{};
  }
  static bool IgnoreNull() { return true; }
  template <typename STATE, typename OP>
  static void Combine(const STATE &source, STATE &target,
                      duckdb::AggregateInputData &input)
  {
    if (!source.count)
      return;
    const bool keeps_source=
        input.combine_type == duckdb::AggregateCombineType::PRESERVE_INPUT;
    if (!target.count && !keeps_source)
    {
      target= source;
      return;
    }
    if (!target.count)
      target.set_separator({source.separator, source.separator_size},
                           input.allocator);
    typename STATE::Text *next;
    for (auto *text= source.first; text; text= next)
    {
      next= text->next;
      if (target.is_new(text->key()))
        target.add(keeps_source
                       ? STATE::make(text->key(), text->text(),
                                     text->sorts_by_key ? std::string_view()
                                                        : text->order(),
                                     text->sorts_by_key, input.allocator)
                       : text,
                   input.allocator);
    }
  }
  template <typename T, typename STATE>
  static void Finalize(STATE &state, T &target,
                       duckdb::AggregateFinalizeData &data)
  {
    if (!state.count)
    {
      data.ReturnNull();
      return;
    }
    if (state.count == 1)
    {
      const auto text= state.first->text();
      target= duckdb::StringVector::AddString(data.result, text.data(), text.size());
      return;
    }
    std::vector<const typename STATE::Text *> texts;
    texts.reserve(state.count);
    size_t size= (state.count - 1) * state.separator_size;
    for (const auto *text= state.first; text; text= text->next)
    {
      texts.push_back(text);
      size+= text->text_size;
    }
    std::stable_sort(texts.begin(), texts.end(), [](const auto *a, const auto *b) {
      return a->order() < b->order();
    });
    target= duckdb::StringVector::EmptyString(data.result, size);
    char *to= target.GetDataWriteable();
    for (const auto *text : texts)
    {
      if (text != texts[0])
      {
        memcpy(to, state.separator, state.separator_size);
        to+= state.separator_size;
      }
      memcpy(to, text->text().data(), text->text_size);
      to+= text->text_size;
    }
    target.Finalize();
  }
};

/** The bytes of create_sort_key(), which is a BIGINT if it is short */
static std::string_view sort_bytes(const duckdb::UnifiedVectorFormat &column,
                                   duckdb::idx_t row, bool is_number,
                                   char (&buffer)[8])
{
  row= column.sel->get_index(row);
  if (!is_number)
  {
    const auto &bytes=
        duckdb::UnifiedVectorFormat::GetData<duckdb::string_t>(column)[row];
    return {bytes.GetData(), bytes.GetSize()};
  }
  const uint64_t number=
      (uint64_t) duckdb::UnifiedVectorFormat::GetData<int64_t>(column)[row] ^
      (1ULL << 63);
  for (int i= 0; i < 8; i++)
    buffer[i]= (char) (number >> (56 - 8 * i));
  return {buffer, sizeof(buffer)};
}

/** @tparam SORTS_BY_KEY  the third argument is a sort key and not a text */
template <bool SORTS_BY_KEY>
static void add_distinct_texts(duckdb::Vector inputs[],
                               duckdb::AggregateInputData &input,
                               duckdb::idx_t input_count,
                               duckdb::Vector &states, duckdb::idx_t count)
{
  duckdb::UnifiedVectorFormat texts, separators, keys, orders, targets;
  auto is_number= [](const duckdb::Vector &column) {
    return column.GetType().id() == duckdb::LogicalTypeId::BIGINT;
  };
  const bool is_sorted= input_count > 3;
  const bool by_number= is_sorted && is_number(inputs[3]),
             number_as_key= is_number(inputs[2]);
  if (is_sorted)
    inputs[3].ToUnifiedFormat(orders);
  /* Numbers become text only in a chunk that has a new one */
  const bool is_text=
      inputs[0].GetType().id() == duckdb::LogicalTypeId::VARCHAR;
  std::optional<duckdb::Vector> converted;
  inputs[0].ToUnifiedFormat(texts);
  inputs[1].ToUnifiedFormat(separators);
  inputs[2].ToUnifiedFormat(keys);
  states.ToUnifiedFormat(targets);
  for (duckdb::idx_t row= 0; row < count; row++)
  {
    if (!texts.validity.RowIsValid(texts.sel->get_index(row)))
      continue;
    auto &state= *duckdb::UnifiedVectorFormat::GetData<DistinctState *>(
        targets)[targets.sel->get_index(row)];
    char key_buffer[8], order_buffer[8];
    if (!state.count)
      state.set_separator(sort_bytes(separators, row, false, key_buffer),
                          input.allocator);
    const auto key= sort_bytes(keys, row, number_as_key, key_buffer);
    if (!state.is_new(key))
      continue;
    if (!is_text && !converted)
    {
      converted.emplace(LogicalType::VARCHAR, count);
      duckdb::VectorOperations::DefaultCast(inputs[0], *converted, count);
      converted->ToUnifiedFormat(texts);
    }
    state.add(DistinctState::make(
                  key, sort_bytes(texts, row, false, order_buffer),
                  is_sorted ? sort_bytes(orders, row, by_number, order_buffer)
                            : std::string_view(),
                  SORTS_BY_KEY, input.allocator),
              input.allocator);
  }
}

struct IntegerGroup
{
  int64_t first;
  int64_t *slots;
  size_t count, capacity;
  duckdb::string_t separator;

  int64_t &place(int64_t value)
  {
    size_t i= duckdb::Hash(value) & (capacity - 1);
    while (slots[i] != first && slots[i] != value)
      i= (i + 1) & (capacity - 1);
    return slots[i];
  }

  void add(int64_t value, duckdb::string_t sep, duckdb::ArenaAllocator &arena)
  {
    if (!count)
    {
      first= value;
      separator= sep;
      if (!sep.IsInlined())
      {
        char *copy= reinterpret_cast<char *>(arena.Allocate(sep.GetSize()));
        memcpy(copy, sep.GetData(), sep.GetSize());
        separator= duckdb::string_t(copy, sep.GetSize());
      }
      count= 1;
      return;
    }
    if (value == first || (capacity && place(value) == value))
      return;
    if (count * 2 > capacity)
    {
      const auto previous= slots;
      const size_t used= capacity;
      capacity= used ? 2 * used : 8;
      slots= reinterpret_cast<int64_t *>(
          arena.AllocateAligned(capacity * sizeof(int64_t)));
      std::fill_n(slots, capacity, first);
      for (size_t i= 0; i < used; i++)
        if (previous[i] != first)
          place(previous[i])= previous[i];
    }
    place(value)= value;
    count++;
  }

  static bool IgnoreNull() { return true; }

  template <class A, class B, class STATE, class OP>
  static void Operation(STATE &state, A value, B sep,
                        duckdb::AggregateBinaryInput &input)
  {
    state.add(value, sep, input.input.allocator);
  }

  template <class STATE, class OP>
  static void Combine(const STATE &source, STATE &target,
                      duckdb::AggregateInputData &input)
  {
    if (source.count)
      target.add(source.first, source.separator, input.allocator);
    for (size_t i= 0; i < source.capacity; i++)
      if (source.slots[i] != source.first)
        target.add(source.slots[i], source.separator, input.allocator);
  }

  template <class T, class STATE>
  static void Finalize(STATE &state, T &target,
                       duckdb::AggregateFinalizeData &data)
  {
    if (!state.count)
    {
      data.ReturnNull();
      return;
    }
    char buffer[21];
    auto print= [&](int64_t value) {
      return std::to_chars(buffer, buffer + sizeof(buffer), value).ptr - buffer;
    };
    if (state.count == 1)
    {
      target= duckdb::StringVector::AddString(data.result, buffer, print(state.first));
      return;
    }
    std::vector<int64_t> numbers;
    numbers.reserve(state.count);
    numbers.push_back(state.first);
    for (size_t i= 0; i < state.capacity; i++)
      if (state.slots[i] != state.first)
        numbers.push_back(state.slots[i]);
    std::sort(numbers.begin(), numbers.end());
    std::string text;
    for (auto value : numbers)
    {
      if (!text.empty())
        text.append(state.separator.GetData(), state.separator.GetSize());
      text.append(buffer, print(value));
    }
    target= duckdb::StringVector::AddString(data.result, text);
  }
};

void register_mariadb_collation_functions(duckdb::DatabaseInstance &db)
{
  auto &catalog= duckdb::Catalog::GetSystemCatalog(db);
  auto transaction= duckdb::CatalogTransaction::GetSystemTransaction(db);
  duckdb::AggregateFunctionSet sorted_sets{
      duckdb::Identifier(MARIADB_CONCAT_SORTED)};
  auto integers= duckdb::AggregateFunction::BinaryAggregate<
      IntegerGroup, int64_t, duckdb::string_t, duckdb::string_t, IntegerGroup>(
      LogicalType::BIGINT, LogicalType::VARCHAR, LogicalType::VARCHAR);
  sorted_sets.AddFunction(std::move(integers));
  for (const int kind : {0, 1, 2})
  {
    using duckdb::AggregateFunction;
    const auto TEXT= LogicalType::VARCHAR;
    const bool sorts_by_key= kind == 2;
    duckdb::vector<LogicalType> arguments{
        sorts_by_key ? LogicalType::ANY : LogicalType::ANY_PARAMS(TEXT), TEXT};
    arguments.push_back(sorts_by_key ? LogicalType::ANY
                                     : LogicalType::ANY_PARAMS(TEXT));
    if (kind == 1)
      arguments.push_back(LogicalType::ANY);
    AggregateFunction distinct(
        duckdb::Identifier(kind ? MARIADB_CONCAT_SORTED
                                : MARIADB_CONCAT_DISTINCT),
        std::move(arguments), TEXT,
        AggregateFunction::StateSize<DistinctState>,
        AggregateFunction::StateInitialize<DistinctState, DistinctFunction>,
        sorts_by_key ? add_distinct_texts<true> : add_distinct_texts<false>,
        AggregateFunction::StateCombine<DistinctState, DistinctFunction>,
        AggregateFunction::StateFinalize<DistinctState, duckdb::string_t,
                                         DistinctFunction>,
        duckdb::FunctionNullHandling::DEFAULT_NULL_HANDLING);
    if (kind)
    {
      sorted_sets.AddFunction(std::move(distinct));
      if (kind == 1)
        continue;
    }
    duckdb::CreateAggregateFunctionInfo info=
        kind ? duckdb::CreateAggregateFunctionInfo(std::move(sorted_sets))
             : duckdb::CreateAggregateFunctionInfo(distinct);
    info.on_conflict= duckdb::OnCreateConflict::REPLACE_ON_CONFLICT;
    catalog.CreateFunction(transaction, info);
  }
  const auto TEXT= LogicalType::VARCHAR, NUMBER= LogicalType::INTEGER;
  for (auto function :
       {duckdb::ScalarFunction(WEIGHTS, {TEXT, NUMBER}, LogicalType::BLOB,
                               weights_func, bind_collation),
        duckdb::ScalarFunction(EQUAL_KEY, {TEXT, NUMBER}, LogicalType::BLOB,
                               equal_key_func, bind_collation),
        duckdb::ScalarFunction(TEXT_KEY, {TEXT, NUMBER}, LogicalType::BLOB,
                               text_key_func, bind_collation),
        duckdb::ScalarFunction(LIKE, {TEXT, TEXT, NUMBER, NUMBER},
                               LogicalType::BOOLEAN, like_func, bind_like),
        duckdb::ScalarFunction(LOCATE,
                               {TEXT, TEXT, LogicalType::BIGINT, NUMBER},
                               LogicalType::BIGINT, locate_func,
                               bind_collation),
        duckdb::ScalarFunction(MARIADB_SUBSTR,
                               {TEXT, LogicalType::BIGINT, LogicalType::BIGINT},
                               TEXT, substr_func),
        duckdb::ScalarFunction(MARIADB_RIGHT, {TEXT, LogicalType::BIGINT},
                               TEXT, right_func),
        /* DuckDB keeps a letter and its accents together */
        duckdb::ScalarFunction("reverse", {TEXT}, TEXT, reverse_func)})
  {
    duckdb::CreateScalarFunctionInfo info(function);
    info.on_conflict= duckdb::OnCreateConflict::REPLACE_ON_CONFLICT;
    catalog.CreateFunction(transaction, info);
  }
  for (const char *name : {MARIADB_LOWER, MARIADB_UPPER})
  {
    const auto function= name == std::string(MARIADB_LOWER) ? case_func<false>
                                                             : case_func<true>;
    duckdb::ScalarFunctionSet set{duckdb::Identifier(name)};
    set.AddFunction(duckdb::ScalarFunction({TEXT}, TEXT, function));
    set.AddFunction(
        duckdb::ScalarFunction({TEXT, NUMBER}, TEXT, function, bind_collation));
    duckdb::CreateScalarFunctionInfo info(std::move(set));
    info.on_conflict= duckdb::OnCreateConflict::REPLACE_ON_CONFLICT;
    catalog.CreateFunction(transaction, info);
  }
  auto strip_accents= duckdb::StripAccentsFun::GetFunction();
  strip_accents.SetFunctionCallback(strip_accents_func);
  duckdb::CreateScalarFunctionInfo info(std::move(strip_accents));
  info.on_conflict= duckdb::OnCreateConflict::REPLACE_ON_CONFLICT;
  catalog.CreateFunction(transaction, info);
}

} // namespace myduck
