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
#include "json_lib.h"

#include "duckdb_mariadb_json.h"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/common/exception/binder_exception.hpp"
#include "duckdb/common/vector_operations/unary_executor.hpp"
#include "duckdb/execution/expression_executor_state.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"

#include <string>

namespace myduck
{

using duckdb::LogicalType;

namespace
{

/*
  A document and a path in it, read by the parser of MariaDB. It keeps pointers
  into the document, and a short string_t has its text inside.
*/
class JsonReader
{
public:
  explicit JsonReader(const std::string &path) : m_path_text(path)
  {
    init_alloc_root(PSI_NOT_INSTRUMENTED, &m_root, 1024, 0, MYF(0));
#ifdef JSON_DEPTH_DEFAULT
    init(&m_engine.stack, sizeof(int));
    init(&m_path.steps, sizeof(json_path_step_t));
    init(&m_counters, sizeof(int));
#endif
    const auto *text= (const uchar *) m_path_text.data();
    m_has_path= !json_path_setup(&m_path, &my_charset_utf8mb4_bin, text,
                                 text + m_path_text.size());
  }
  ~JsonReader() { free_root(&m_root, MYF(0)); }
  JsonReader(const JsonReader &)= delete;
  JsonReader &operator=(const JsonReader &)= delete;

  bool has_path() const { return m_has_path; }
  /* Paths that can find more than one value, or count from the end */
  bool is_simple() const
  {
    return !(m_path.types_used & (JSON_PATH_WILD | JSON_PATH_DOUBLE_WILD |
                                  JSON_PATH_ARRAY_RANGE |
                                  JSON_PATH_NEGATIVE_INDEX));
  }

  enum class Found
  {
    YES,
    NO,
    BROKEN
  };

  Found find(const duckdb::string_t &document)
  {
    scan(document.GetData(), document.GetSize());
#ifdef JSON_DEPTH_DEFAULT
    m_step= (json_path_step_t *) m_path.steps.buffer;
#else
    m_step= m_path.steps;
#endif
    return find_next();
  }

  /* JSON_VALUE(): the first scalar with this path */
  bool value(const duckdb::string_t &document, std::string &result)
  {
    for (Found found= find(document); found == Found::YES; found= find_next())
    {
      if (json_read_value(&m_engine) ||
          m_engine.value_type == JSON_VALUE_NULL)
        return false;
      if (json_value_scalar(&m_engine))
      {
        if (m_engine.value_type == JSON_VALUE_TRUE ||
            m_engine.value_type == JSON_VALUE_FALSE)
          result= m_engine.value_type == JSON_VALUE_TRUE ? "1" : "0";
        else
          return unescape(m_engine.value, m_engine.value_len, result);
        return true;
      }
      if (json_skip_level(&m_engine) || json_scan_next(&m_engine))
        return false;
    }
    return false;
  }

  /* JSON_EXTRACT() with one path */
  bool extract(const duckdb::string_t &document, std::string &result)
  {
    if (find(document) != Found::YES || json_read_value(&m_engine))
      return false;
    m_type= m_engine.value_type;
    const uchar *begin= m_engine.value_begin, *end= m_engine.value_end;
    if (json_value_scalar(&m_engine))
    {
      m_value= m_engine.value;
      m_value_length= m_engine.value_len;
    }
    else
    {
      if (json_skip_level(&m_engine))
        return false;
      end= m_engine.s.c_str;
    }
    while (!json_scan_next(&m_engine))
    {
    }
    if (m_engine.s.error)
      return false;
    const std::string part((const char *) begin, end - begin);
    return format(part, result);
  }

  /* What MariaDB compares with text */
  bool extract_text(const duckdb::string_t &document, std::string &result)
  {
    if (!extract(document, result))
      return false;
    return m_type != JSON_VALUE_STRING ||
           unescape(m_value, m_value_length, result);
  }

  /* ... and with a number */
  bool extract_number(const duckdb::string_t &document, double &result)
  {
    if (!extract(document, m_formatted))
      return false;
    result= m_type == JSON_VALUE_TRUE;
    if (m_type == JSON_VALUE_NUMBER || m_type == JSON_VALUE_STRING)
    {
      char *end;
      int error;
      result= my_charset_utf8mb4_bin.strntod((char *) m_value, m_value_length,
                                             &end, &error);
    }
    return true;
  }

  bool is_valid(const duckdb::string_t &document)
  {
    scan(document.GetData(), document.GetSize());
    return ends_well();
  }

  const char *type(const duckdb::string_t &document)
  {
    scan(document.GetData(), document.GetSize());
    if (json_read_value(&m_engine))
      return nullptr;
    const char *name= "NULL";
    switch (m_engine.value_type)
    {
    case JSON_VALUE_OBJECT: name= "OBJECT"; break;
    case JSON_VALUE_ARRAY: name= "ARRAY"; break;
    case JSON_VALUE_STRING: name= "STRING"; break;
    case JSON_VALUE_NUMBER:
      name= m_engine.num_flags & JSON_NUM_FRAC_PART ? "DOUBLE" : "INTEGER";
      break;
    case JSON_VALUE_TRUE:
    case JSON_VALUE_FALSE: name= "BOOLEAN"; break;
    default: break;
    }
    return ends_well() ? name : nullptr;
  }

private:
  bool ends_well()
  {
    while (!json_scan_next(&m_engine))
    {
    }
    return !m_engine.s.error;
  }

#ifdef JSON_DEPTH_DEFAULT
  void init(MEM_ROOT_DYNAMIC_ARRAY *array, size_t size)
  {
    mem_root_dynamic_array_init(&m_root, PSI_NOT_INSTRUMENTED, array, size,
                                nullptr, JSON_DEPTH_DEFAULT, JSON_DEPTH_INC,
                                MYF(0));
  }
#endif

  void scan(const char *text, size_t length)
  {
    json_scan_start(&m_engine, &my_charset_utf8mb4_bin, (const uchar *) text,
                    (const uchar *) text + length);
  }

  auto counters()
  {
#ifdef JSON_DEPTH_DEFAULT
    return &m_counters;
#else
    return m_counters;
#endif
  }

  Found find_next()
  {
    if (!json_find_path(&m_engine, &m_path, &m_step, counters()))
      return Found::YES;
    return m_engine.s.error ? Found::BROKEN : Found::NO;
  }

  static bool unescape(const uchar *text, size_t length, std::string &result)
  {
    result.resize(length * my_charset_utf8mb4_bin.mbmaxlen);
    auto *buffer= (uchar *) &result[0];
    const int unescaped=
        json_unescape(&my_charset_utf8mb4_bin, text, text + length,
                      &my_charset_utf8mb4_bin, buffer, buffer + result.size());
    result.resize(std::max(unescaped, 0));
    return unescaped >= 0;
  }

  /* As JSON_LOOSE(): {"a": 1, "b": [1, 2]} */
  bool format(const std::string &part, std::string &result)
  {
    result.clear();
    scan(part.data(), part.size());
    bool is_first= true;
    do
    {
      switch (m_engine.state)
      {
      case JST_KEY: {
        const uchar *begin= m_engine.s.c_str, *end;
        do
          end= m_engine.s.c_str;
        while (!json_read_keyname_chr(&m_engine));
        if (m_engine.s.error)
          return false;
        if (!is_first)
          result+= ", ";
        result+= '"';
        result.append((const char *) begin, end - begin);
        result+= "\": ";
        if (!add_value(result, is_first))
          return false;
        break;
      }
      case JST_VALUE:
        if (!is_first)
          result+= ", ";
        if (!add_value(result, is_first))
          return false;
        break;
      case JST_OBJ_END:
      case JST_ARRAY_END:
        result+= m_engine.state == JST_OBJ_END ? '}' : ']';
        is_first= false;
        break;
      default:
        break;
      }
    } while (!json_scan_next(&m_engine));
    return !m_engine.s.error;
  }

  bool add_value(std::string &result, bool &is_first)
  {
    if (json_read_value(&m_engine))
      return false;
    is_first= !json_value_scalar(&m_engine);
    if (is_first)
      result+= m_engine.value_type == JSON_VALUE_OBJECT ? '{' : '[';
    else
      result.append((const char *) m_engine.value_begin,
                    m_engine.value_end - m_engine.value_begin);
    return true;
  }

  std::string m_path_text, m_formatted;
  MEM_ROOT m_root;
  json_engine_t m_engine= {};
  json_path_t m_path= {};
  /* The parser of MariaDB 11 has arrays of a fixed size */
#ifdef JSON_DEPTH_DEFAULT
  MEM_ROOT_DYNAMIC_ARRAY m_counters;
#else
  int m_counters[JSON_DEPTH_LIMIT];
#endif
  json_path_step_t *m_step= nullptr;
  json_value_types m_type= JSON_VALUE_NULL;
  const uchar *m_value= nullptr;
  size_t m_value_length= 0;
  bool m_has_path;
};

struct JsonPathData : public duckdb::FunctionData
{
  explicit JsonPathData(std::string path) : path(std::move(path)) {}
  duckdb::unique_ptr<duckdb::FunctionData> Copy() const override
  {
    return duckdb::make_uniq<JsonPathData>(path);
  }
  bool Equals(const duckdb::FunctionData &other) const override
  {
    return path == other.Cast<JsonPathData>().path;
  }
  std::string path;
};

} // namespace

static duckdb::unique_ptr<duckdb::FunctionData>
bind_path(duckdb::BindScalarFunctionInput &input)
{
  const auto path= input.GetNonNullConstant(1).ToString();
  const JsonReader reader(path);
  if (!reader.has_path() || !reader.is_simple())
    throw duckdb::BinderException("a JSON path that only MariaDB knows");
  return duckdb::make_uniq<JsonPathData>(path);
}

template <bool (JsonReader::*READ)(const duckdb::string_t &,
                                             std::string &)>
static void text_func(duckdb::DataChunk &args, duckdb::ExpressionState &state,
                      duckdb::Vector &result)
{
  JsonReader reader(state.expr.Cast<duckdb::BoundFunctionExpression>()
                        .BindInfo()
                        ->Cast<JsonPathData>()
                        .path);
  std::string text;
  duckdb::UnaryExecutor::Execute<duckdb::string_t, duckdb::string_t>(
      args.data[0], result, args.size(),
      [&](const duckdb::string_t &document) -> duckdb::optional<duckdb::string_t> {
        if (!(reader.*READ)(document, text))
          return duckdb::nullopt;
        return duckdb::StringVector::AddString(result, text);
      });
}

static void number_func(duckdb::DataChunk &args, duckdb::ExpressionState &state,
                        duckdb::Vector &result)
{
  JsonReader reader(state.expr.Cast<duckdb::BoundFunctionExpression>()
                        .BindInfo()
                        ->Cast<JsonPathData>()
                        .path);
  duckdb::UnaryExecutor::Execute<duckdb::string_t, double>(
      args.data[0], result, args.size(),
      [&](const duckdb::string_t &document) -> duckdb::optional<double> {
        double number;
        if (!reader.extract_number(document, number))
          return duckdb::nullopt;
        return number;
      });
}

static void exists_func(duckdb::DataChunk &args, duckdb::ExpressionState &state,
                        duckdb::Vector &result)
{
  JsonReader reader(state.expr.Cast<duckdb::BoundFunctionExpression>()
                        .BindInfo()
                        ->Cast<JsonPathData>()
                        .path);
  duckdb::UnaryExecutor::Execute<duckdb::string_t, bool>(
      args.data[0], result, args.size(),
      [&](const duckdb::string_t &document) -> duckdb::optional<bool> {
        const auto found= reader.find(document);
        if (found == JsonReader::Found::BROKEN)
          return duckdb::nullopt;
        return found == JsonReader::Found::YES;
      });
}

static void valid_func(duckdb::DataChunk &args, duckdb::ExpressionState &,
                       duckdb::Vector &result)
{
  JsonReader reader("$");
  duckdb::UnaryExecutor::Execute<duckdb::string_t, bool>(
      args.data[0], result, args.size(),
      [&](const duckdb::string_t &document) {
        return reader.is_valid(document);
      });
}

static void type_func(duckdb::DataChunk &args, duckdb::ExpressionState &,
                      duckdb::Vector &result)
{
  JsonReader reader("$");
  duckdb::UnaryExecutor::Execute<duckdb::string_t, duckdb::string_t>(
      args.data[0], result, args.size(),
      [&](const duckdb::string_t &document)
          -> duckdb::optional<duckdb::string_t> {
        const char *type= reader.type(document);
        if (!type)
          return duckdb::nullopt;
        return duckdb::string_t(type, (uint32_t) strlen(type));
      });
}

void register_mariadb_json_functions(duckdb::DatabaseInstance &db)
{
  auto &catalog= duckdb::Catalog::GetSystemCatalog(db);
  auto transaction= duckdb::CatalogTransaction::GetSystemTransaction(db);
  auto add= [&](const char *name, const LogicalType &type,
                duckdb::scalar_function_t function) {
    duckdb::ScalarFunctionSet set{duckdb::Identifier(name)};
    set.AddFunction(
        duckdb::ScalarFunction({LogicalType::VARCHAR, LogicalType::VARCHAR},
                               type, std::move(function), bind_path));
    duckdb::CreateScalarFunctionInfo info(std::move(set));
    info.on_conflict= duckdb::OnCreateConflict::ALTER_ON_CONFLICT;
    catalog.CreateFunction(transaction, info);
  };
  add(MARIADB_JSON_VALUE, LogicalType::VARCHAR,
      text_func<&JsonReader::value>);
  add(MARIADB_JSON_EXTRACT, LogicalType::VARCHAR,
      text_func<&JsonReader::extract>);
  add(MARIADB_JSON_TEXT, LogicalType::VARCHAR,
      text_func<&JsonReader::extract_text>);
  add(MARIADB_JSON_NUMBER, LogicalType::DOUBLE, number_func);
  add(MARIADB_JSON_EXISTS, LogicalType::BOOLEAN, exists_func);
  auto add_check= [&](const char *name, const LogicalType &type,
                      duckdb::scalar_function_t function) {
    duckdb::ScalarFunctionSet set{duckdb::Identifier(name)};
    set.AddFunction(duckdb::ScalarFunction({LogicalType::VARCHAR}, type,
                                           std::move(function)));
    duckdb::CreateScalarFunctionInfo info(std::move(set));
    info.on_conflict= duckdb::OnCreateConflict::REPLACE_ON_CONFLICT;
    catalog.CreateFunction(transaction, info);
  };
  add_check(MARIADB_JSON_VALID, LogicalType::BOOLEAN, valid_func);
  add_check(MARIADB_JSON_TYPE, LogicalType::VARCHAR, type_func);
}

} // namespace myduck
