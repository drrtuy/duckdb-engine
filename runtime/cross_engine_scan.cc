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
#include "sql_class.h"
#include "field.h"
#include "handler.h"
#include "mysqld.h"
#include "sql_time.h"
#include "log.h"

#undef UNKNOWN

#include "cross_engine_scan.h"
#include "fiber_scan.h"
#include "ddl_convertor.h"
#include "duckdb_charset_collation.h"
#include "duckdb_config.h"
#include "duckdb_context.h"
#include "duckdb_log.h"
#include "duckdb_timezone.h"
#include "quack_guard/quack_guard.hpp"

#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/date.hpp"
#include "duckdb/common/types/datetime.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/string_vector.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "duckdb/main/error_manager.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb/parser/keyword_helper.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/table_filter_set.hpp"

namespace myduck
{

/* ----------------------------------------------------------------
   Thread-local registry of external (non-DuckDB) tables
   ---------------------------------------------------------------- */

/* Rows of a table that the session has read itself, before DuckDB starts */
struct SessionRows
{
  duckdb::unique_ptr<duckdb::ColumnDataCollection> rows;
  std::unordered_map<duckdb::idx_t, duckdb::idx_t> places;
};

struct ExternalTable
{
  std::vector<TABLE *> handlers;
  std::string where_sql;
  bool read_by_session= false;
  std::shared_ptr<SessionRows> session_rows;
};

static thread_local std::unordered_map<std::string, ExternalTable>
    tls_external_tables;
static thread_local std::string tls_external_default_db;

std::string external_table_key(const std::string &db, const std::string &name)
{
  auto escaped= [](const std::string &part) {
    return duckdb::KeywordHelper::WriteQuoted(
        lower_case_table_names ? duckdb::StringUtil::Lower(part) : part, '"');
  };
  return escaped(db) + "." + escaped(name);
}

void set_external_default_db(const std::string &db)
{
  tls_external_default_db= db;
}

void register_external_table(TABLE *table, const std::string &where_sql,
                             bool read_by_session)
{
  auto &entry= tls_external_tables[external_table_key(
      std::string(table->s->db.str, table->s->db.length),
      std::string(table->s->table_name.str, table->s->table_name.length))];
  if (entry.handlers.empty())
    entry.where_sql= where_sql;
  else if (!entry.where_sql.empty())
    entry.where_sql= where_sql.empty()
                         ? std::string()
                         : "(" + entry.where_sql + ") OR (" + where_sql + ")";
  entry.handlers.push_back(table);
  entry.read_by_session|= read_by_session;
}

void clear_external_tables()
{
  tls_external_tables.clear();
  tls_external_default_db.clear();
}

static ExternalTable *find_external_table(const std::string &key)
{
  auto it= tls_external_tables.find(key);
  return it == tls_external_tables.end() ? nullptr : &it->second;
}

/* ----------------------------------------------------------------
   MariaDB Field → DuckDB LogicalType mapping
   ---------------------------------------------------------------- */

static duckdb::LogicalType field_to_logical_type(const Field *field)
{
  bool is_unsigned= (field->flags & UNSIGNED_FLAG) != 0;

  switch (field->real_type())
  {
  case MYSQL_TYPE_TINY:
    return is_unsigned ? duckdb::LogicalType::UTINYINT
                       : duckdb::LogicalType::TINYINT;
  case MYSQL_TYPE_SHORT:
    return is_unsigned ? duckdb::LogicalType::USMALLINT
                       : duckdb::LogicalType::SMALLINT;
  case MYSQL_TYPE_INT24:
  case MYSQL_TYPE_LONG:
    return is_unsigned ? duckdb::LogicalType::UINTEGER
                       : duckdb::LogicalType::INTEGER;
  case MYSQL_TYPE_LONGLONG:
    return is_unsigned ? duckdb::LogicalType::UBIGINT
                       : duckdb::LogicalType::BIGINT;
  case MYSQL_TYPE_FLOAT:
    return duckdb::LogicalType::FLOAT;
  case MYSQL_TYPE_DOUBLE:
    return duckdb::LogicalType::DOUBLE;
  case MYSQL_TYPE_DECIMAL:
  case MYSQL_TYPE_NEWDECIMAL: {
    auto *df= static_cast<const Field_new_decimal *>(field);
    uint prec= df->precision > 38 ? 38 : df->precision;
    return duckdb::LogicalType::DECIMAL(prec, df->dec);
  }
  case MYSQL_TYPE_DATE:
  case MYSQL_TYPE_NEWDATE:
    return duckdb::LogicalType::DATE;
  case MYSQL_TYPE_TIME:
  case MYSQL_TYPE_TIME2:
    return duckdb::LogicalType::TIME;
  case MYSQL_TYPE_DATETIME:
  case MYSQL_TYPE_DATETIME2:
    return duckdb::LogicalType::TIMESTAMP;
  case MYSQL_TYPE_TIMESTAMP:
  case MYSQL_TYPE_TIMESTAMP2:
    return duckdb::LogicalType::TIMESTAMP_TZ;
  case MYSQL_TYPE_YEAR:
    return duckdb::LogicalType::INTEGER;
  case MYSQL_TYPE_BIT:
  case MYSQL_TYPE_GEOMETRY:
    return duckdb::LogicalType::BLOB;
  case MYSQL_TYPE_BLOB:
  case MYSQL_TYPE_TINY_BLOB:
  case MYSQL_TYPE_MEDIUM_BLOB:
  case MYSQL_TYPE_LONG_BLOB:
    return field->has_charset() ? duckdb::LogicalType::VARCHAR
                                : duckdb::LogicalType::BLOB;
  case MYSQL_TYPE_STRING:
  case MYSQL_TYPE_VARCHAR:
  case MYSQL_TYPE_VAR_STRING:
    if (is_uuid_field(field))
      return duckdb::LogicalType::UUID;
    /* BINARY/VARBINARY (no charset) hold raw bytes → BLOB, not VARCHAR. */
    return field->has_charset() ? duckdb::LogicalType::VARCHAR
                                : duckdb::LogicalType::BLOB;
  case MYSQL_TYPE_SET:
  case MYSQL_TYPE_ENUM:
    return duckdb::LogicalType::VARCHAR;
  default:
    return duckdb::LogicalType::VARCHAR;
  }
}

/* ----------------------------------------------------------------
   Write a MariaDB Field value into a duckdb::Vector
   ---------------------------------------------------------------- */

/*
  Write one Field into column vector `vec` at `row`.  Switches on the
  target vector's logical type (not the field width) so integers land in
  their exact physical slot with no per-cell cast, and BLOB bytes are
  stored raw rather than parsed for \x escapes.
*/
static void write_field_to_vector(Field *field, duckdb::Vector &vec,
                                   duckdb::idx_t row)
{
  if (field->is_null())
  {
    duckdb::FlatVector::SetNull(vec, row, true);
    return;
  }

  switch (vec.GetType().id())
  {
  case duckdb::LogicalTypeId::TINYINT:
    duckdb::FlatVector::GetDataMutable<int8_t>(vec)[row]=
        static_cast<int8_t>(field->val_int());
    return;
  case duckdb::LogicalTypeId::SMALLINT:
    duckdb::FlatVector::GetDataMutable<int16_t>(vec)[row]=
        static_cast<int16_t>(field->val_int());
    return;
  case duckdb::LogicalTypeId::INTEGER:
    duckdb::FlatVector::GetDataMutable<int32_t>(vec)[row]=
        static_cast<int32_t>(field->val_int());
    return;
  case duckdb::LogicalTypeId::BIGINT:
    duckdb::FlatVector::GetDataMutable<int64_t>(vec)[row]= field->val_int();
    return;
  case duckdb::LogicalTypeId::UTINYINT:
    duckdb::FlatVector::GetDataMutable<uint8_t>(vec)[row]=
        static_cast<uint8_t>(field->val_uint());
    return;
  case duckdb::LogicalTypeId::USMALLINT:
    duckdb::FlatVector::GetDataMutable<uint16_t>(vec)[row]=
        static_cast<uint16_t>(field->val_uint());
    return;
  case duckdb::LogicalTypeId::UINTEGER:
    duckdb::FlatVector::GetDataMutable<uint32_t>(vec)[row]=
        static_cast<uint32_t>(field->val_uint());
    return;
  case duckdb::LogicalTypeId::UBIGINT:
    duckdb::FlatVector::GetDataMutable<uint64_t>(vec)[row]= field->val_uint();
    return;
  case duckdb::LogicalTypeId::FLOAT:
    duckdb::FlatVector::GetDataMutable<float>(vec)[row]=
        static_cast<float>(field->val_real());
    return;
  case duckdb::LogicalTypeId::DOUBLE:
    duckdb::FlatVector::GetDataMutable<double>(vec)[row]= field->val_real();
    return;
  case duckdb::LogicalTypeId::TIME: {
    MYSQL_TIME tm;
    field->get_date(&tm, date_mode_t(0));
    int64_t micros=
        (tm.hour * 3600LL + tm.minute * 60LL + tm.second) * 1000000LL +
        tm.second_part;
    if (tm.neg)
      micros= -micros;
    duckdb::FlatVector::GetDataMutable<duckdb::dtime_t>(vec)[row]=
        duckdb::dtime_t(micros);
    return;
  }
  case duckdb::LogicalTypeId::TIMESTAMP_TZ:
    /* The column is TIMESTAMP_TZ; a string would be cast as UTC. */
    duckdb::FlatVector::GetDataMutable<duckdb::timestamp_tz_t>(vec)[row]=
        duckdb::timestamp_tz_t(myduck::get_timestamp_epoch_us(field));
    return;
  case duckdb::LogicalTypeId::BLOB: {
    char raw_buf[128];
    String buf(raw_buf, sizeof(raw_buf), &my_charset_bin);
    String *s= field->val_str(&buf);
    if (!s)
    {
      duckdb::FlatVector::SetNull(vec, row, true);
      return;
    }
    /* Raw bytes: the overload below does not interpret \x escapes. */
    duckdb::FlatVector::GetDataMutable<duckdb::string_t>(vec)[row]=
        duckdb::StringVector::AddStringOrBlob(vec, s->ptr(), s->length());
    return;
  }
  case duckdb::LogicalTypeId::VARCHAR: {
    char raw_buf[128];
    String buf(raw_buf, sizeof(raw_buf), &my_charset_bin);
    String *s= field->val_str(&buf);
    if (!s)
    {
      duckdb::FlatVector::SetNull(vec, row, true);
      return;
    }
    String converted;
    s= text_as_utf8(s, converted);
    if (!duckdb::Value::StringIsValid(s->ptr(), s->length()))
      throw duckdb::ErrorManager::InvalidUnicodeError(
          std::string(s->ptr(), s->length()), "_mdb_scan");
    duckdb::FlatVector::GetDataMutable<duckdb::string_t>(vec)[row]=
        duckdb::StringVector::AddStringOrBlob(vec, s->ptr(), s->length());
    return;
  }
  case duckdb::LogicalTypeId::DATE:
  case duckdb::LogicalTypeId::TIMESTAMP: {
    MYSQL_TIME time;
    if (!field->get_date(&time,
                         date_mode_t((ulonglong) TIME_FUZZY_DATES |
                                     (ulonglong) TIME_INVALID_DATES)) &&
        write_date_to_vector(time, vec, row))
      return;
    throw duckdb::InvalidInputException("a date without a day or month");
  }
  case duckdb::LogicalTypeId::UUID: {
    char raw_buf[128];
    String buf(raw_buf, sizeof(raw_buf), &my_charset_bin);
    String *s= field->val_str(&buf);
    if (!s)
    {
      duckdb::FlatVector::SetNull(vec, row, true);
      return;
    }
    vec.SetValue(row, duckdb::Value::UUID(std::string(s->ptr(), s->length())));
    return;
  }
  default: {
    /* DECIMAL, ...: a string literal cast to the column. */
    char raw_buf[128];
    String buf(raw_buf, sizeof(raw_buf), &my_charset_bin);
    String *s= field->val_str(&buf);
    if (!s)
    {
      duckdb::FlatVector::SetNull(vec, row, true);
      return;
    }
    vec.SetValue(row, duckdb::Value(std::string(s->ptr(), s->length())));
    return;
  }
  }
}

/* ----------------------------------------------------------------
   DuckDB table function: _mdb_scan
   Wraps ha_rnd_init / ha_rnd_next on a MariaDB TABLE*.
   ---------------------------------------------------------------- */

struct MdbScanBindData : duckdb::FunctionData
{
  std::string table_key;
  std::string where_sql;
  TABLE *table= nullptr;
  std::shared_ptr<SessionRows> session_rows;

  duckdb::unique_ptr<duckdb::FunctionData> Copy() const override
  {
    auto copy= duckdb::make_uniq<MdbScanBindData>();
    copy->table_key= table_key;
    copy->where_sql= where_sql;
    copy->table= table;
    copy->session_rows= session_rows;
    return duckdb::unique_ptr<duckdb::FunctionData>(std::move(copy));
  }

  bool Equals(const duckdb::FunctionData &other) const override
  {
    return table == other.Cast<MdbScanBindData>().table;
  }
};

const charset_info_st *external_collation(const duckdb::LogicalGet &get,
                                          size_t column)
{
  const auto *data= dynamic_cast<const MdbScanBindData *>(get.bind_data.get());
  if (!data || !data->table || column >= get.names.size())
    return nullptr;
  for (Field **field= data->table->field; *field; field++)
    if ((*field)->has_charset() &&
        duckdb::Identifier(std::string((*field)->field_name.str,
                                       (*field)->field_name.length)) ==
            get.names[column])
      return (*field)->charset();
  return nullptr;
}

struct MdbScanGlobalState : duckdb::GlobalTableFunctionState
{
  bool scan_started= false;
  bool finished= false;
  TABLE *table= nullptr;
  duckdb::vector<duckdb::idx_t> column_ids;
  std::string where_sql;

  std::shared_ptr<SessionRows> session_rows;
  duckdb::ColumnDataScanState session_scan;
  duckdb::DataChunk session_chunk;

  /* Fiber-based scan for predicate pushdown */
  std::unique_ptr<FiberScanState> fiber;

  idx_t MaxThreads() const override { return 1; }
};

static bool is_old_row(TABLE *table)
{
  return table->versioned() && !table->vers_end_field()->is_max();
}

/*
  Reads the rows of an external table through the session's own handler, on the
  session's own thread. A handler and the transaction behind it must not be used
  by several threads, and DuckDB may scan a table more often, and from more
  threads, than the statement names it.
*/
static bool read_rows_by_session(THD *thd, ExternalTable &external)
{
  TABLE *table= external.handlers[0];
  auto session_rows= std::make_shared<SessionRows>();
  duckdb::vector<duckdb::LogicalType> types;
  std::vector<Field *> fields;
  for (Field **field= table->field; *field; field++)
  {
    const uint index= (*field)->field_index;
    bool used= false;
    for (const TABLE *handler : external.handlers)
      used|= bitmap_is_set(handler->read_set, index);
    /* DuckDB asks for the first column when it only counts rows. */
    if (!used && index)
      continue;
    session_rows->places[index]= types.size();
    types.push_back(field_to_logical_type(*field));
    fields.push_back(used ? *field : nullptr);
  }
  for (Field *field : fields)
    if (field)
      field->register_field_in_read_map();
  if (table->versioned())
    bitmap_set_bit(table->read_set, table->vers_end_field()->field_index);
  types.push_back(duckdb::LogicalType::BOOLEAN);

  auto &context= *get_thd_context(thd)->get_connection().context;
  session_rows->rows= duckdb::make_uniq<duckdb::ColumnDataCollection>(
      duckdb::BufferManager::GetBufferManager(context), types);
  duckdb::DataChunk chunk;
  chunk.Initialize(duckdb::Allocator::DefaultAllocator(), types);
  duckdb::ColumnDataAppendState append;
  session_rows->rows->InitializeAppend(append);
  duckdb::idx_t count= 0;
  auto flush= [&]() {
    chunk.data[fields.size()].Reference(duckdb::Value::BOOLEAN(true),
                                        duckdb::count_t(count));
    chunk.SetChildCardinality(count);
    session_rows->rows->Append(append, chunk);
    chunk.Reset();
    count= 0;
  };

  Sql_mode_instant_remove no_padding(thd, MODE_PAD_CHAR_TO_FULL_LENGTH);
  handler *file= table->file;
  int error= 0;
  DBUG_EXECUTE_IF("duckdb_mdb_scan_init_error",
                  error= HA_ERR_LOCK_WAIT_TIMEOUT;);
  if (!error)
    error= file->ha_rnd_init(true);
  if (error)
  {
    file->print_error(error, MYF(0));
    return true;
  }
  struct Scan_guard
  {
    handler *file;
    ~Scan_guard()
    {
      file->extra(HA_EXTRA_NO_CACHE);
      file->ha_rnd_end();
    }
  } guard{file};
  file->extra(HA_EXTRA_CACHE);

  while (!thd->killed)
  {
    error= file->ha_rnd_next(table->record[0]);
    DBUG_EXECUTE_IF("duckdb_mdb_scan_read_error",
                    if (!error && count == 50) error= HA_ERR_LOCK_WAIT_TIMEOUT;);
    if (error)
      break;
    if (is_old_row(table))
      continue;
    for (size_t i= 0; i < fields.size(); i++)
      if (fields[i])
        write_field_to_vector(fields[i], chunk.data[i], count);
      else
        duckdb::FlatVector::SetNull(chunk.data[i], count, true);
    if (++count == STANDARD_VECTOR_SIZE)
      flush();
  }
  if (thd->killed)
    return true;
  if (error != HA_ERR_END_OF_FILE)
  {
    file->print_error(error, MYF(0));
    return true;
  }
  if (count)
    flush();
  external.session_rows= std::move(session_rows);
  return false;
}

bool read_external_tables(THD *thd, std::string &error)
{
  try
  {
    for (auto &entry : tls_external_tables)
      if (entry.second.read_by_session &&
          read_rows_by_session(thd, entry.second))
      {
        error= thd->get_stmt_da()->is_error() ? thd->get_stmt_da()->message()
                                              : "unknown error";
        return true;
      }
    return false;
  }
  catch (const std::exception &e)
  {
    error= duckdb::ErrorData(e).Message();
  }
  catch (...)
  {
    error= "unknown exception";
  }
  return true;
}

static bool is_date(const Field *field)
{
  switch (field->real_type())
  {
  case MYSQL_TYPE_DATE:
  case MYSQL_TYPE_NEWDATE:
  case MYSQL_TYPE_DATETIME:
  case MYSQL_TYPE_DATETIME2:
    return true;
  default:
    return false;
  }
}

static bool has_incomplete_date(Field *field)
{
  MYSQL_TIME time;
  if (field->is_null() ||
      field->get_date(&time, date_mode_t((ulonglong) TIME_FUZZY_DATES |
                                         (ulonglong) TIME_INVALID_DATES)))
    return false;
  return !time.year || !time.month || !time.day ||
         !duckdb::Date::IsValid(time.year, time.month, time.day);
}

static bool session_reads_incomplete_date(THD *thd, TABLE *table,
                                          const std::vector<Field *> &dates)
{
  for (Field *field : dates)
    field->register_field_in_read_map();
  handler *file= table->file;
  if (file->ha_rnd_init(true))
    return false;
  bool found= false;
  while (!found && !thd->killed && !file->ha_rnd_next(table->record[0]))
    found= std::any_of(dates.begin(), dates.end(), has_incomplete_date);
  file->ha_rnd_end();
  return found;
}

static void resume_fiber(FiberScanState &state)
{
  THD *session= _current_thd();
  struct st_my_thread_var *mysys= my_thread_var;
  set_current_thd(state.fiber_thd);
  if (state.fiber_thd && state.fiber_thd->mysys_var)
    set_mysys_var(state.fiber_thd->mysys_var);

  if (!state.fiber_started)
  {
    fiber_context_spawn(&state.ctx, fiber_scan_func, &state);
    state.fiber_started= true;
  }
  else
  {
    state.buffer.Reset();
    fiber_context_continue(&state.ctx);
  }

  set_current_thd(session);
  set_mysys_var(mysys);
}

static bool background_reads_incomplete_date(TABLE *table,
                                             const std::vector<Field *> &dates,
                                             const std::string &where)
{
  std::string condition;
  for (const Field *field : dates)
  {
    std::string name= "`";
    for (const char *c= field->field_name.str; *c; c++)
      name+= *c == '`' ? "``" : std::string(1, *c);
    name+= "`";
    condition+= (condition.empty() ? "" : " OR ") + name +
                " < '0001-01-01' OR DAYOFMONTH(" + name + ") = 0 OR MONTH(" + name + ") = 0 OR DAYOFMONTH(" + name +
                ") > DAYOFMONTH(LAST_DAY(" + name + "))";
  }
  condition= "(" + condition + ")";
  if (!where.empty())
    condition= "(" + where + ") AND " + condition;
  FiberScanState state;
  if (state.init(table, {table->s->fields}, {duckdb::LogicalType::BIGINT},
                 condition + " LIMIT 1"))
    return false;
  resume_fiber(state);
  return !state.error && state.buffer.size();
}

bool external_tables_have_incomplete_dates(THD *thd)
{
  for (const auto &entry : tls_external_tables)
  {
    const ExternalTable &external= entry.second;
    TABLE *table= external.handlers[0];
    std::vector<Field *> dates;
    for (Field **field= table->field; *field; field++)
      if (is_date(*field) &&
          std::any_of(external.handlers.begin(), external.handlers.end(),
                      [&](const TABLE *handler) {
                        return bitmap_is_set(handler->read_set,
                                             (*field)->field_index);
                      }))
        dates.push_back(*field);
    if (dates.empty())
      continue;
    if (external.read_by_session
            ? session_reads_incomplete_date(thd, table, dates)
            : background_reads_incomplete_date(table, dates,
                                               external.where_sql))
      return true;
  }
  return false;
}

static duckdb::unique_ptr<duckdb::FunctionData>
mdb_scan_bind(duckdb::ClientContext &context,
              duckdb::TableFunctionBindInput &input,
              duckdb::vector<duckdb::LogicalType> &return_types,
              duckdb::vector<duckdb::Identifier> &names)
{
  /* Quack clients never reach MariaDB tables through this path */
  if (quack_guard::IsQuackSession(context))
    throw duckdb::PermissionException("_mdb_scan: not available over Quack");

  auto key= input.inputs[0].GetValue<std::string>();

  ExternalTable *external= find_external_table(key);
  if (!external)
    throw duckdb::BinderException("_mdb_scan: table '%s' not found in "
                                  "external table registry",
                                  key.c_str());

  TABLE *tbl= external->handlers[0];
  for (Field **f= tbl->field; *f && (*f)->invisible == VISIBLE; f++)
  {
    names.emplace_back(
        std::string((*f)->field_name.str, (*f)->field_name.length));
    auto type= field_to_logical_type(*f);
    if (type.id() == duckdb::LogicalTypeId::VARCHAR && (*f)->has_charset() &&
        !get_thd_force_no_collation(tbl->in_use))
    {
      std::string warning;
      const auto collation= get_duckdb_collation((*f)->charset(), warning);
      if (collation != COLLATION_BINARY)
        type= duckdb::LogicalType::VARCHAR_COLLATION(collation);
    }
    return_types.push_back(std::move(type));
  }

  auto data= duckdb::make_uniq<MdbScanBindData>();
  data->table_key= key;
  data->where_sql= external->where_sql;
  data->table= tbl;
  data->session_rows= external->session_rows;
  return duckdb::unique_ptr<duckdb::FunctionData>(std::move(data));
}

static duckdb::unique_ptr<duckdb::GlobalTableFunctionState>
mdb_scan_init_global(duckdb::ClientContext &context,
                     duckdb::TableFunctionInitInput &input)
{
  auto &bind_data= input.bind_data->Cast<MdbScanBindData>();
  auto state= duckdb::make_uniq<MdbScanGlobalState>();
  state->table= bind_data.table;
  state->column_ids= input.column_ids;
  state->where_sql= bind_data.where_sql;
  state->session_rows= bind_data.session_rows;

  return duckdb::unique_ptr<duckdb::GlobalTableFunctionState>(
      std::move(state));
}

static void mdb_scan_function(duckdb::ClientContext &context,
                              duckdb::TableFunctionInput &input,
                              duckdb::DataChunk &output)
{
  auto &state= input.global_state->Cast<MdbScanGlobalState>();

  if (state.finished)
  {
    output.SetChildCardinality(0);
    return;
  }

  TABLE *tbl= state.table;
  if (!tbl)
  {
    output.SetChildCardinality(0);
    state.finished= true;
    return;
  }

  if (state.session_rows)
  {
    const auto &rows= *state.session_rows->rows;
    if (!state.scan_started)
    {
      duckdb::vector<duckdb::column_t> places;
      for (auto column : state.column_ids)
      {
        const auto place= state.session_rows->places.find(column);
        if (place != state.session_rows->places.end())
          places.push_back(place->second);
        else if (column >= tbl->s->fields)
          places.push_back(rows.ColumnCount() - 1);
        else
          throw duckdb::InvalidInputException(
              "_mdb_scan of `%s`.`%s`: column `%s` was not read",
              std::string(tbl->s->db.str, tbl->s->db.length),
              std::string(tbl->s->table_name.str, tbl->s->table_name.length),
              std::string(tbl->field[column]->field_name.str));
      }
      rows.InitializeScan(state.session_scan, std::move(places));
      rows.InitializeScanChunk(state.session_scan, state.session_chunk);
      state.scan_started= true;
    }
    if (!rows.Scan(state.session_scan, state.session_chunk))
    {
      output.SetChildCardinality(0);
      state.finished= true;
      return;
    }
    output.Reference(state.session_chunk);
    return;
  }

  /* ---- Lazy fiber initialization on first call ---- */
  if (!state.scan_started)
  {
    duckdb::vector<duckdb::LogicalType> col_types;
    uint nfields= tbl->s->fields;
    for (auto col_idx : state.column_ids)
    {
      if (col_idx >= nfields)
        col_types.push_back(duckdb::LogicalType::BIGINT);
      else
        col_types.push_back(field_to_logical_type(tbl->field[col_idx]));
    }

    state.fiber= std::make_unique<FiberScanState>();
    if (state.fiber->init(tbl, state.column_ids, col_types, state.where_sql))
    {
      state.finished= true;
      output.SetChildCardinality(0);
      state.fiber.reset();
      return;
    }
    state.scan_started= true;
  }

  /* ---- Fiber-based scan path ---- */
  if (state.fiber)
  {
    /*
      Save caller TLS and install fiber THD context.
      Fibers share the OS thread, so we must swap current_thd and
      my_thread_var manually around spawn/continue.
    */
    resume_fiber(*state.fiber);

    if (state.fiber->error)
    {
      state.finished= true;
      throw duckdb::InvalidInputException(
          "_mdb_scan of `%s`.`%s` failed: %s", state.fiber->db_name,
          state.fiber->table_name,
          state.fiber->error_msg.empty() ? std::string("unknown error")
                                         : state.fiber->error_msg);
    }

    if (state.fiber->buffer.size() > 0)
    {
      output.Reference(state.fiber->buffer);
      if (state.fiber->finished)
        state.finished= true;
    }
    else
    {
      output.SetChildCardinality(0);
      state.finished= true;
    }
    return;
  }
}

/* ----------------------------------------------------------------
   Replacement scan callback
   ---------------------------------------------------------------- */

duckdb::unique_ptr<duckdb::TableRef> mariadb_replacement_scan(
    duckdb::ClientContext &context, duckdb::ReplacementScanInput &input,
    duckdb::optional_ptr<duckdb::ReplacementScanData> data)
{
  if (quack_guard::IsQuackSession(context))
    return nullptr;

  const std::string key= external_table_key(
      input.schema_name.empty() ? tls_external_default_db : input.schema_name,
      input.table_name);
  if (!find_external_table(key))
    return nullptr;

  auto ref= duckdb::make_uniq<duckdb::TableFunctionRef>();

  duckdb::vector<duckdb::unique_ptr<duckdb::ParsedExpression>> children;
  children.push_back(
      duckdb::ConstantExpression::FromValue(duckdb::Value(key)));
  ref->function= duckdb::make_uniq<duckdb::FunctionExpression>(
      "_mdb_scan", std::move(children));
  ref->alias= duckdb::Identifier(input.table_name);

  if (myduck::duckdb_log_options & LOG_DUCKDB_QUERY)
    sql_print_information(
        "DuckDB cross-engine: replacement scan redirected %s to _mdb_scan",
        key.c_str());

  return duckdb::unique_ptr<duckdb::TableRef>(std::move(ref));
}

/* ----------------------------------------------------------------
   Registration
   ---------------------------------------------------------------- */

void register_cross_engine_scan(duckdb::DatabaseInstance &db)
{
  duckdb::TableFunction mdb_scan("_mdb_scan", {duckdb::LogicalType::VARCHAR},
                                 mdb_scan_function, mdb_scan_bind,
                                 mdb_scan_init_global);
  mdb_scan.projection_pushdown= true;
  mdb_scan.filter_pushdown= false;

  duckdb::CreateTableFunctionInfo info(std::move(mdb_scan));
  auto &catalog= duckdb::Catalog::GetSystemCatalog(db);
  auto transaction= duckdb::CatalogTransaction::GetSystemTransaction(db);
  catalog.CreateFunction(transaction, info);

  auto &config= duckdb::DBConfig::GetConfig(db);
  config.replacement_scans.emplace_back(mariadb_replacement_scan);

  sql_print_information("DuckDB: cross-engine scan registered "
                        "(_mdb_scan + replacement scan)");
}

} /* namespace myduck */
