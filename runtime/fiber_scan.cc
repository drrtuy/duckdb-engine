/*
  Copyright (c) 2026, MariaDB Foundation.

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
#include "item.h"
#include "sql_parse.h"
#include "sql_lex.h"
#include "sql_base.h"
#include "sql_select.h"
#include "transaction.h"

#undef UNKNOWN

#include "fiber_scan.h"
#include "duckdb_context.h"
#include "duckdb_log.h"
#include "duckdb_timezone.h"
#include "tztime.h"
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/types/date.hpp"
#include "duckdb/common/types/time.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/string_vector.hpp"
#include "duckdb/main/error_manager.hpp"

MYSQL_THD create_background_thd();
void destroy_background_thd(MYSQL_THD thd);

namespace myduck
{

/* ----------------------------------------------------------------
   Item → duckdb::Vector conversion
   ---------------------------------------------------------------- */

/*
  A MariaDB TIMESTAMP (or any temporal item) as a TIMESTAMPTZ instant. A
  string would be cast as UTC, not in the session time zone. The scan's
  columns are TIMESTAMP fields, so the field path is the one used; the
  fallback reads local time in thd's time_zone, copied from the user's
  session in FiberScanState::init().
*/
static bool item_to_timestamptz(THD *thd, Item *item,
                                duckdb::timestamp_tz_t &out)
{
  Item *real= item->real_item();
  if (real->type() == Item::FIELD_ITEM &&
      static_cast<Item_field *>(real)->field->type() == MYSQL_TYPE_TIMESTAMP)
  {
    out= duckdb::timestamp_tz_t(
        get_timestamp_epoch_us(static_cast<Item_field *>(real)->field));
    return true;
  }

  MYSQL_TIME tm;
  if (item->get_date(thd, &tm, date_mode_t((ulonglong) TIME_FUZZY_DATES)))
    return false;
  if (!tm.year && !tm.month && !tm.day)
  {
    out= duckdb::timestamp_tz_t(zero_timestamp_epoch_us);
    return true;
  }
  uint error= 0;
  my_time_t sec= thd->variables.time_zone->TIME_to_gmt_sec(&tm, &error);
  if (!sec && error)
    return false;
  out= duckdb::timestamp_tz_t(
      (int64_t) sec * 1000000LL + (int64_t) tm.second_part);
  return true;
}

/* A MariaDB TIME item as DuckDB micros-since-midnight, sign preserved. */
static bool item_to_time(THD *thd, Item *item, duckdb::dtime_t &out)
{
  MYSQL_TIME tm;
  if (item->get_time(thd, &tm))
    return false;
  int64_t micros= (tm.hour * 3600LL + tm.minute * 60LL + tm.second) * 1000000LL +
                  tm.second_part;
  out= duckdb::dtime_t(tm.neg ? -micros : micros);
  return true;
}

String *text_as_utf8(String *text, String &buffer)
{
  const CHARSET_INFO *charset= text->charset();
  if (charset == &my_charset_bin ||
      (charset->state & MY_CS_UNICODE && charset->mbminlen == 1))
    return text;
  uint errors;
  buffer.copy(text->ptr(), text->length(), charset, &my_charset_utf8mb4_bin,
              &errors);
  return &buffer;
}

static void write_text_to_vector(Item *item, duckdb::Vector &vec,
                                 duckdb::idx_t row)
{
  char raw_buf[128];
  String buf(raw_buf, sizeof(raw_buf), &my_charset_bin);
  String *s= item->val_str(&buf);
  if (!s)
  {
    duckdb::FlatVector::SetNull(vec, row, true);
    return;
  }
  vec.SetValue(row, duckdb::Value(std::string(s->ptr(), s->length())));
}

bool write_date_to_vector(const MYSQL_TIME &time, duckdb::Vector &vec,
                          duckdb::idx_t row)
{
  duckdb::date_t date;
  if (!duckdb::Date::TryFromDate(time.year, time.month, time.day, date))
    return false;
  if (vec.GetType().id() == duckdb::LogicalTypeId::DATE)
    duckdb::FlatVector::GetDataMutable<duckdb::date_t>(vec)[row]= date;
  else
    duckdb::FlatVector::GetDataMutable<duckdb::timestamp_t>(vec)[row]=
        duckdb::Timestamp::FromDatetime(
            date, duckdb::Time::FromTime(time.hour, time.minute, time.second,
                                         (int32_t) time.second_part));
  return true;
}

/*
  Write one Item into column vector `vec` at `row`, without building a
  temporary duckdb::Value for the hot numeric/string/BLOB/TIME/TIMESTAMP_TZ
  types. Cast-driven types (DATE, DATETIME, DECIMAL, UUID, ...) keep the
  Value + SetValue cast path.
*/
void write_item_to_vector(THD *thd, Item *item, duckdb::Vector &vec,
                          duckdb::idx_t row)
{
  if (item->is_null())
  {
    duckdb::FlatVector::SetNull(vec, row, true);
    return;
  }

  const duckdb::LogicalType &type= vec.GetType();
  switch (type.id())
  {
  case duckdb::LogicalTypeId::TINYINT:
    duckdb::FlatVector::GetDataMutable<int8_t>(vec)[row]=
        static_cast<int8_t>(item->val_int());
    return;
  case duckdb::LogicalTypeId::SMALLINT:
    duckdb::FlatVector::GetDataMutable<int16_t>(vec)[row]=
        static_cast<int16_t>(item->val_int());
    return;
  case duckdb::LogicalTypeId::INTEGER:
    duckdb::FlatVector::GetDataMutable<int32_t>(vec)[row]=
        static_cast<int32_t>(item->val_int());
    return;
  case duckdb::LogicalTypeId::BIGINT:
    duckdb::FlatVector::GetDataMutable<int64_t>(vec)[row]= item->val_int();
    return;
  case duckdb::LogicalTypeId::UTINYINT:
    duckdb::FlatVector::GetDataMutable<uint8_t>(vec)[row]=
        static_cast<uint8_t>(item->val_uint());
    return;
  case duckdb::LogicalTypeId::USMALLINT:
    duckdb::FlatVector::GetDataMutable<uint16_t>(vec)[row]=
        static_cast<uint16_t>(item->val_uint());
    return;
  case duckdb::LogicalTypeId::UINTEGER:
    duckdb::FlatVector::GetDataMutable<uint32_t>(vec)[row]=
        static_cast<uint32_t>(item->val_uint());
    return;
  case duckdb::LogicalTypeId::UBIGINT:
    duckdb::FlatVector::GetDataMutable<uint64_t>(vec)[row]= item->val_uint();
    return;
  case duckdb::LogicalTypeId::FLOAT:
    duckdb::FlatVector::GetDataMutable<float>(vec)[row]=
        static_cast<float>(item->val_real());
    return;
  case duckdb::LogicalTypeId::DOUBLE:
    duckdb::FlatVector::GetDataMutable<double>(vec)[row]= item->val_real();
    return;
  case duckdb::LogicalTypeId::TIME: {
    duckdb::dtime_t t;
    if (!item_to_time(thd, item, t))
    {
      duckdb::FlatVector::SetNull(vec, row, true);
      return;
    }
    duckdb::FlatVector::GetDataMutable<duckdb::dtime_t>(vec)[row]= t;
    return;
  }
  case duckdb::LogicalTypeId::TIMESTAMP_TZ: {
    duckdb::timestamp_tz_t ts;
    if (!item_to_timestamptz(thd, item, ts))
    {
      duckdb::FlatVector::SetNull(vec, row, true);
      return;
    }
    duckdb::FlatVector::GetDataMutable<duckdb::timestamp_tz_t>(vec)[row]= ts;
    return;
  }
  case duckdb::LogicalTypeId::DATE:
  case duckdb::LogicalTypeId::TIMESTAMP: {
    MYSQL_TIME time;
    if (!item->get_date(thd, &time,
                        date_mode_t((ulonglong) TIME_FUZZY_DATES |
                                    (ulonglong) TIME_INVALID_DATES)) &&
        write_date_to_vector(time, vec, row))
      return;
    write_text_to_vector(item, vec, row);
    return;
  }
  case duckdb::LogicalTypeId::BLOB: {
    char raw_buf[128];
    String buf(raw_buf, sizeof(raw_buf), &my_charset_bin);
    String *s= item->val_str(&buf);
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
    String *s= item->val_str(&buf);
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
  default:
    write_text_to_vector(item, vec, row);
    return;
  }
}

/* ----------------------------------------------------------------
   select_to_duckdb implementation
   ---------------------------------------------------------------- */

select_to_duckdb::select_to_duckdb(THD *thd_arg,
                                   struct fiber_context *ctx,
                                   duckdb::DataChunk *buffer,
                                   const duckdb::vector<duckdb::LogicalType> *types)
  : select_result_interceptor(thd_arg),
    ctx_(ctx),
    buffer_(buffer),
    types_(types),
    row_count_(0),
    finished_(false),
    error_(false)
{}

int select_to_duckdb::send_data(List<Item> &items)
{
  List_iterator_fast<Item> it(items);
  Item *item;
  duckdb::idx_t col= 0;

  try
  {
    while ((item= it++))
    {
      if (col < types_->size())
        write_item_to_vector(thd, item, buffer_->data[col], row_count_);
      col++;
    }
  }
  catch (const std::exception &ex)
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC,
             duckdb::ErrorData(ex).RawMessage().c_str(), "DuckDB");
    return -1;
  }
  catch (...)
  {
    my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC, "unknown exception",
             "DuckDB");
    return -1;
  }
  row_count_++;

  if (row_count_ >= STANDARD_VECTOR_SIZE)
  {
    try
    {
      buffer_->SetChildCardinality(row_count_);
    }
    catch (const std::exception &ex)
    {
      my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC,
               duckdb::ErrorData(ex).RawMessage().c_str(), "DuckDB");
      return -1;
    }
    catch (...)
    {
      my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC, "unknown exception",
               "DuckDB");
      return -1;
    }
    row_count_= 0;
    fiber_context_yield(ctx_);
  }

  return thd->killed ? -1 : 0;
}

bool select_to_duckdb::send_eof()
{
  if (row_count_ > 0)
  {
    try
    {
      buffer_->SetChildCardinality(row_count_);
    }
    catch (const std::exception &ex)
    {
      my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC,
               duckdb::ErrorData(ex).RawMessage().c_str(), "DuckDB");
      row_count_= 0;
      error_= true;
      finished_= true;
      return true;
    }
    catch (...)
    {
      my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC, "unknown exception",
               "DuckDB");
      row_count_= 0;
      error_= true;
      finished_= true;
      return true;
    }
    row_count_= 0;
  }
  finished_= true;
  return false;
}

void select_to_duckdb::abort_result_set()
{
  error_= true;
  finished_= true;
}

/* ----------------------------------------------------------------
   FiberScanState
   ---------------------------------------------------------------- */

int FiberScanState::init(TABLE *tbl,
                         const duckdb::vector<duckdb::idx_t> &col_ids,
                         const duckdb::vector<duckdb::LogicalType> &col_types,
                         const std::string &where_sql, DuckdbThdContext *context)
{
  try
  {
    table= tbl;
    column_ids= col_ids;
    types= col_types;
    where_clause= where_sql;

    if (tbl->s->db.str)
      db_name.assign(tbl->s->db.str, tbl->s->db.length);
    if (tbl->s->table_name.str)
      table_name.assign(tbl->s->table_name.str, tbl->s->table_name.length);

    buffer.Initialize(duckdb::Allocator::DefaultAllocator(), types);
  }
  catch (...)
  {
    return 1;
  }

  size_t fiber_stack_size= FIBER_STACK_SIZE;
#if defined(FIBER_ASAN_ENABLED) || defined(WITH_UBSAN)
  size_t configured_stack_size= static_cast<size_t>(my_thread_stack_size);
  if (configured_stack_size > fiber_stack_size)
    fiber_stack_size= configured_stack_size;
#endif
  if (fiber_context_init(&ctx, fiber_stack_size))
    return 1;

  fiber_thd= create_background_thd();
  if (!fiber_thd)
  {
    fiber_context_destroy(&ctx);
    return 1;
  }

  /* Grant full privileges so the fiber can open any table */
  /* privilege_t on older servers, access_t (explicit ctor) on newer ones */
  fiber_thd->security_ctx->master_access=
      decltype(fiber_thd->security_ctx->master_access)(ALL_KNOWN_ACL);

  /* Disable query cache — fiber queries are internal, not cacheable */
  fiber_thd->query_cache_is_applicable= 0;

  /*
    The synthetic SELECT's WHERE text holds the user's temporal literals;
    read them in the user's time_zone, not the global default.
  */
  if (tbl->in_use)
  {
    const auto &variables= tbl->in_use->variables;
    fiber_thd->variables.time_zone= variables.time_zone;
    fiber_thd->variables.sql_mode=
        variables.sql_mode &
        ~(MODE_NO_BACKSLASH_ESCAPES | MODE_PAD_CHAR_TO_FULL_LENGTH);
    fiber_thd->variables.old_behavior= variables.old_behavior;
    fiber_thd->variables.default_week_format= variables.default_week_format;
    fiber_thd->start_time= tbl->in_use->start_time;
    fiber_thd->start_time_sec_part= tbl->in_use->start_time_sec_part;
    fiber_thd->set_query_id(tbl->in_use->query_id);
    fiber_thd->variables.div_precincrement= variables.div_precincrement;
    fiber_thd->variables.character_set_client= &my_charset_utf8mb4_general_ci;
    fiber_thd->variables.collation_connection= variables.collation_connection;
    fiber_thd->variables.lock_wait_timeout= variables.lock_wait_timeout;
    fiber_thd->variables.option_bits|= OPTION_BIG_SELECTS | OPTION_AUTOCOMMIT;
    fiber_thd->variables.option_bits&= ~OPTION_NOT_AUTOCOMMIT;
    fiber_thd->server_status|= SERVER_STATUS_AUTOCOMMIT;
    fiber_thd->variables.tx_isolation= variables.tx_isolation;
    fiber_thd->tx_isolation= tbl->in_use->tx_isolation;
    fiber_thd->update_charset();
    this->session= tbl->in_use;
    this->session_ctx= context;
    session_ctx->add_background_reader(session, fiber_thd);
  }

  return 0;
}

FiberScanState::~FiberScanState()
{
  if (fiber_started && !finished)
  {
    if (fiber_thd)
      fiber_thd->set_killed_no_mutex(KILL_QUERY);

    /*
      Swap TLS to fiber context before resuming so the fiber can
      finish cleanly (same pattern as mdb_scan_function).
    */
    THD *prev_thd= _current_thd();
    struct st_my_thread_var *prev_mysys= my_thread_var;

    set_current_thd(fiber_thd);
    if (fiber_thd && fiber_thd->mysys_var)
      set_mysys_var(fiber_thd->mysys_var);

    while (!finished)
    {
      try
      {
        buffer.Reset();
      }
      catch (...)
      {
      }
      int rc= fiber_context_continue(&ctx);
      if (rc <= 0)  /* 0 = fiber returned, -1 = error */
        break;
    }

    set_current_thd(prev_thd);
    set_mysys_var(prev_mysys);
  }

  delete result;
  result= nullptr;

  if (fiber_thd)
  {
    if (session_ctx)
      session_ctx->remove_background_reader(fiber_thd);
    THD *saved= _current_thd();
    set_current_thd(nullptr);
    destroy_background_thd(fiber_thd);
    set_current_thd(saved);
    fiber_thd= nullptr;
  }

  fiber_context_destroy(&ctx);
}

/* ----------------------------------------------------------------
   Build synthetic SELECT from column_ids + WHERE
   ---------------------------------------------------------------- */

static std::string escape_backticks(const char *s)
{
  std::string out;
  for (; *s; s++)
  {
    if (*s == '`')
      out+= "``";
    else
      out+= *s;
  }
  return out;
}

static std::string build_synthetic_select(FiberScanState *state)
{
  std::string sql= "SELECT ";

  bool first= true;
  uint nfields= state->table->s->fields;
  for (auto col_idx : state->column_ids)
  {
    if (!first)
      sql+= ", ";
    first= false;

    if (col_idx >= nfields)
    {
      sql+= "NULL";
      continue;
    }
    Field *field= state->table->field[col_idx];
    sql+= '`';
    sql+= escape_backticks(field->field_name.str);
    sql+= '`';
  }

  if (first)
    sql+= "*";

  sql+= " FROM `";
  sql+= escape_backticks(state->db_name.c_str());
  sql+= "`.`";
  sql+= escape_backticks(state->table_name.c_str());
  sql+= '`';

  if (!state->where_clause.empty())
  {
    sql+= " WHERE ";
    sql+= state->where_clause;
  }

  return sql;
}

/*
  Runs the parsed SELECT without queuing behind waiting statements. The session
  that the scan works for has the table open and locked, so a statement that
  waits for that session must not hold up the scan.
*/
static void run_synthetic_select(THD *thd)
{
  LEX *lex= thd->lex;
  TABLE_LIST *tables= lex->query_tables;
  for (TABLE_LIST *table= tables; table; table= table->next_global)
    table->lock_type= TL_READ_HIGH_PRIORITY;

  if (!open_and_lock_tables(thd, tables, true,
                            MYSQL_OPEN_FORCE_SHARED_HIGH_PRIO_MDL |
                                MYSQL_OPEN_IGNORE_FLUSH))
    handle_select(thd, lex, lex->result, 0);

  lex->unit.cleanup();
  if (thd->killed && !thd->is_error())
    my_error(ER_QUERY_INTERRUPTED, MYF(0));
  if (thd->is_error())
    trans_rollback_stmt(thd);
  else
  {
    thd->get_stmt_da()->set_overwrite_status(true);
    trans_commit_stmt(thd);
    thd->get_stmt_da()->set_overwrite_status(false);
  }
  close_thread_tables(thd);
  thd->release_transactional_locks();
}

/*
  The background THD has all privileges. The user's own are checked for the
  table only, so the SELECT must not contain anything else.
*/
static bool reads_one_table(THD *thd)
{
  LEX *lex= thd->lex;
  if (lex->sql_command == SQLCOM_SELECT && lex->query_tables &&
      !lex->query_tables->next_global && lex->all_selects_list &&
      !lex->all_selects_list->next_select_in_list() && !lex->exchange)
    return true;
  my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_GENERIC,
           "unexpected condition on another table", "DuckDB");
  return false;
}

static bool is_kill(THD *thd)
{
  return thd->is_error() &&
         thd->get_stmt_da()->sql_errno() == ER_QUERY_INTERRUPTED;
}

/* ----------------------------------------------------------------
   Fiber entry point
   ---------------------------------------------------------------- */

void fiber_scan_func(void *arg)
{
  auto *state= static_cast<FiberScanState *>(arg);
  THD *thd= state->fiber_thd;

  /*
    TLS (current_thd + my_thread_var) is already set by the caller
    (mdb_scan_function) before fiber_context_spawn/continue.
    Do NOT use thd_attach_thd/thd_detach_thd here — they assert
    !current_thd which fails because fibers share the OS thread.
  */

  /* Set thread_stack for check_stack_overrun() — point to fiber's stack */
  thd->thread_stack= reinterpret_cast<char *>(
    fiber_context_stack_top(&state->ctx));

  bool lex_started= false;
  try
  {
    state->result= new select_to_duckdb(thd, &state->ctx,
                                        &state->buffer,
                                        &state->types);

    std::string sql= build_synthetic_select(state);

    if (myduck::duckdb_log_options & LOG_DUCKDB_QUERY)
      sql_print_information("FIBER: synthetic SQL: %s", sql.c_str());

    /* Allocate query buffer on THD mem_root */
    size_t len= sql.size();
    char *buf= static_cast<char *>(thd->alloc(len + 1));
    if (!buf)
    {
      state->error= true;
      state->finished= true;
      return;
    }
    memcpy(buf, sql.c_str(), len + 1);
    thd->set_query_inner(buf, static_cast<uint32>(len),
                         system_charset_info);

    /* Initialize parser */
    lex_start(thd);
    lex_started= true;
    thd->reset_for_next_command();

    Parser_state parser_state;
    if (parser_state.init(thd, buf, len) ||
        parse_sql(thd, &parser_state, NULL) ||
        thd->is_error() || !reads_one_table(thd))
    {
      if (!is_kill(thd))
        sql_print_error("FIBER: parse/init error for: %s", sql.c_str());
      if (thd->is_error())
      {
        if (!is_kill(thd))
          sql_print_error("FIBER: THD error: %s",
                          thd->get_stmt_da()->message());
        state->error_msg= thd->get_stmt_da()->message();
      }
      state->error= true;
      state->finished= true;
      lex_started= false;
      thd->end_statement();
      thd->cleanup_after_query();
      return;
    }

    /* Install our result interceptor */
    thd->lex->result= state->result;

    /* Execute — send_data() will yield when DataChunk is full */
    run_synthetic_select(thd);

    /* Prevent end_statement() from deleting our result interceptor */
    thd->lex->result= NULL;

    if (thd->is_error())
    {
      if (!is_kill(thd))
        sql_print_error("FIBER: execution error: %s",
                        thd->get_stmt_da()->message());
      state->error_msg= thd->get_stmt_da()->message();
      state->error= true;
    }

    if (myduck::duckdb_log_options & LOG_DUCKDB_QUERY)
      sql_print_information("FIBER: finished, buffer rows=%llu error=%d",
                            (ulonglong) state->buffer.size(),
                            (int) state->error);

    lex_started= false;
    thd->end_statement();
    thd->cleanup_after_query();
  }
  catch (const std::exception &ex)
  {
    if (lex_started)
    {
      thd->lex->result= NULL;
      thd->end_statement();
      thd->cleanup_after_query();
    }
    state->error_msg= ex.what();
    state->error= true;
  }
  catch (...)
  {
    if (lex_started)
    {
      thd->lex->result= NULL;
      thd->end_statement();
      thd->cleanup_after_query();
    }
    state->error_msg= "unknown exception";
    state->error= true;
  }

  state->finished= true;
}

} /* namespace myduck */
