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

#include "dml_convertor.h"

#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>

#include "sql_table.h" /* primary_key_name */
#include "sql_time.h"
#include "my_decimal.h"
#include "tztime.h"
#include "duckdb_timezone.h"


static const uint sizeof_trailing_comma= sizeof(", ") - 1;
static const uint sizeof_trailing_and= sizeof(" AND ") - 1;

/*
  Append an SQL identifier to a String, quoted for DuckDB. DuckDB escapes an
  embedded double quote by doubling it; failing to escape lets a crafted
  identifier break out of the quoted name and inject SQL (MDEV-40653).
*/
static void append_quoted_identifier(String &target, const char *name,
                                     size_t length)
{
  target.append(STRING_WITH_LEN("\""));
  for (size_t i= 0; i < length; i++)
  {
    if (name[i] == '"')
      target.append(STRING_WITH_LEN("\""));
    target.append(&name[i], 1);
  }
  target.append(STRING_WITH_LEN("\""));
}

void trim_char(const Field *field, String &value)
{
  if (field->real_type() == MYSQL_TYPE_STRING && field->has_charset())
    value.length((uint32) field->charset()->lengthsp(value.ptr(),
                                                     value.length()));
}

void append_field_value_to_sql(String &target_str, Field *field)
{
  if (field->is_null())
  {
    target_str.append(STRING_WITH_LEN("NULL"));
    return;
  }

  char field_value_buffer[128];
  String field_value(field_value_buffer, sizeof(field_value_buffer),
                     &my_charset_bin);
  field_value.length(0);

  enum_field_types type= field->real_type();
  switch (type)
  {
  case MYSQL_TYPE_TINY:
  case MYSQL_TYPE_SHORT:
  case MYSQL_TYPE_INT24:
  case MYSQL_TYPE_LONG:
  case MYSQL_TYPE_LONGLONG: {
    field->val_str(&field_value);
    target_str.append(field_value);
    break;
  }
  case MYSQL_TYPE_FLOAT:
  case MYSQL_TYPE_DOUBLE: {
    double value= field->val_real();
    std::stringstream ss;
    ss << std::scientific
       << std::setprecision(std::numeric_limits<double>::max_digits10)
       << value;
    std::string d= ss.str();
    target_str.append(d.c_str(), d.length());
    break;
  }
  case MYSQL_TYPE_NEWDECIMAL: {
    my_decimal value;
    Field_new_decimal *decimal_field= static_cast<Field_new_decimal *>(field);
    uint precision= decimal_field->precision;
    uint8 dec= decimal_field->dec;
    if (precision <= 38)
    {
      decimal_field->val_decimal(&value);
      char buff[DECIMAL_MAX_STR_LENGTH + 1];
      int string_length= DECIMAL_MAX_STR_LENGTH + 1;
      decimal2string(&value, buff, &string_length, precision, dec, '0');
      /* DuckDB counts the 0 in 0.123 as a digit, and has a DOUBLE for 39 */
      const bool as_text= precision == 38;
      if (as_text)
        target_str.append('\'');
      target_str.append(buff, string_length);
      if (as_text)
        target_str.append('\'');
    }
    else
    {
      /* A string for a column of any type */
      target_str.append(STRING_WITH_LEN("'"));
      const std::string text= long_decimal_text(field);
      target_str.append(text.data(), text.size());
      target_str.append(STRING_WITH_LEN("'"));
    }
    break;
  }
  case MYSQL_TYPE_DATE:
  case MYSQL_TYPE_NEWDATE: {
    long days= myduck::get_date_days(field);
    if (days <= -myduck::days_at_timestart)
    {
      char buf[64];
      int len= snprintf(buf, sizeof(buf),
                        "duckdb_native_add(DATE '1970-01-01', %ld)", days);
      target_str.append(buf, len);
      break;
    }
    target_str.append(STRING_WITH_LEN("'"));
    field->val_str(&field_value);
    target_str.append(field_value);
    target_str.append(STRING_WITH_LEN("'"));
    break;
  }
  case MYSQL_TYPE_DATETIME:
  case MYSQL_TYPE_DATETIME2: {
    long long micros= myduck::get_datetime_micros(field);
    if (micros < (-myduck::days_at_timestart + 1) * 86400LL * 1000000LL)
    {
      char buf[64];
      int len= snprintf(buf, sizeof(buf), "make_timestamp(%lld)", micros);
      target_str.append(buf, len);
      break;
    }
    target_str.append(STRING_WITH_LEN("'"));
    field->val_str(&field_value);
    target_str.append(field_value);
    target_str.append(STRING_WITH_LEN("'"));
    break;
  }
  case MYSQL_TYPE_YEAR: {
    target_str.append(STRING_WITH_LEN("'"));
    field->val_str(&field_value);
    target_str.append(field_value);
    target_str.append(STRING_WITH_LEN("'"));
    break;
  }
  case MYSQL_TYPE_TIME:
  case MYSQL_TYPE_TIME2: {
    MYSQL_TIME tm;
    field->get_date(&tm, date_mode_t(0));
    int64_t micros=
        (tm.hour * 3600LL + tm.minute * 60LL + tm.second) * 1000000LL +
        tm.second_part;
    if (tm.neg)
      micros= -micros;
    char buf[64];
    int len= snprintf(buf, sizeof(buf), "mariadb_time(%lld)",
                      (long long) micros);
    target_str.append(buf, len);
    break;
  }
  case MYSQL_TYPE_TIMESTAMP:
  case MYSQL_TYPE_TIMESTAMP2: {
    /*
      Write the instant in UTC with an explicit offset: a session
      wall-clock string is ambiguous when clocks go back.
    */
    long long epoch_us= myduck::get_timestamp_epoch_us(field);
    if (epoch_us == myduck::zero_timestamp_epoch_us)
    {
      char buf[64];
      int len= snprintf(buf, sizeof(buf), "to_timestamp(%lld)",
                        epoch_us / 1000000LL);
      target_str.append(buf, len);
      break;
    }
    MYSQL_TIME tm;
    my_tz_OFFSET0->gmt_sec_to_TIME(&tm, (my_time_t) (epoch_us / 1000000LL));
    tm.second_part= (ulong) (epoch_us % 1000000LL);
    char buf[MAX_DATE_STRING_REP_LENGTH];
    int len= my_datetime_to_str(&tm, buf, TIME_SECOND_PART_DIGITS);
    target_str.append(STRING_WITH_LEN("'"));
    target_str.append(buf, len);
    target_str.append(STRING_WITH_LEN("+00'::TIMESTAMPTZ"));
    break;
  }
  case MYSQL_TYPE_SET:
  case MYSQL_TYPE_ENUM:
  case MYSQL_TYPE_BIT:
  case MYSQL_TYPE_GEOMETRY:
  case MYSQL_TYPE_VARCHAR:
  case MYSQL_TYPE_STRING:
  case MYSQL_TYPE_TINY_BLOB:
  case MYSQL_TYPE_BLOB:
  case MYSQL_TYPE_MEDIUM_BLOB:
  case MYSQL_TYPE_LONG_BLOB: {
    field->val_str(&field_value);
    trim_char(field, field_value);

    if (is_uuid_field(field))
    {
      target_str.append(STRING_WITH_LEN("'"));
      target_str.append(field_value);
      target_str.append(STRING_WITH_LEN("'::UUID"));
      break;
    }

    std::string hex_str= toHex(field_value.c_ptr_safe(), field_value.length());

    if (FieldConvertor::convert_type(field) == "BLOB")
    {
      target_str.append(hex_str.c_str(), hex_str.size());
    }
    else
    {
      target_str.append(STRING_WITH_LEN("DECODE("));
      target_str.append(hex_str.c_str(), hex_str.size());
      target_str.append(STRING_WITH_LEN(")::VARCHAR"));
    }
    break;
  }
  default:
    target_str.append(STRING_WITH_LEN("__ERROR__"));
  }
}

static inline void append_table_name(TABLE *table, String &query)
{
  /*
    Use normalized_path to resolve the actual DuckDB table name.
    During ALTER TABLE, table->s->table_name is the final name (e.g.
    "t_tinyint") but the DuckDB table is the temp "#sql-alter-..." table
    created by ha_duckdb::create(). The normalized_path correctly contains
    the temp name.
  */
  DatabaseTableNames dt(table->s->normalized_path.str);
  append_quoted_identifier(query, dt.db_name.c_str(), dt.db_name.length());
  query.append(STRING_WITH_LEN("."));
  append_quoted_identifier(query, dt.table_name.c_str(),
                           dt.table_name.length());
}

static inline void get_write_fields(TABLE *table, std::vector<Field *> &fields)
{
  for (uint i= 0; i < table->s->fields; i++)
  {
    Field *field= table->field[i];
    if (bitmap_is_set(table->write_set, field->field_index))
    {
      fields.push_back(field);
    }
  }
}

std::string DMLConvertor::translate()
{
  char query_buffer[128];
  String query(query_buffer, sizeof(query_buffer), &my_charset_bin);
  query.length(0);

  generate_prefix(query);
  generate_fields_and_values(query);
  generate_where_clause(query);

  return (std::string(query.c_ptr_safe(), query.length()));
}

void DMLConvertor::fill_index_fields_for_where(std::vector<Field *> &fields)
{
  if (m_table->s->primary_key != MAX_KEY && m_row_id != ALL_COLUMNS)
  {
    KEY *key_info= m_table->key_info + m_table->s->primary_key;
    KEY_PART_INFO *key_part= key_info->key_part;
    for (uint j= 0; j < key_info->user_defined_key_parts; j++, key_part++)
    {
      fields.push_back(key_part->field);
    }
  }
  else
  {
    for (uint j= 0; j < m_table->s->fields; j++)
    {
      fields.push_back(m_table->field[j]);
    }
  }
}

static bool depends_on_session(THD *thd, Item *item)
{
  item= item->real_item();
  if (item->type() == Item::FIELD_ITEM)
  {
    const auto type= static_cast<Item_field *>(item)->field->real_type();
    return type == MYSQL_TYPE_TIMESTAMP || type == MYSQL_TYPE_TIMESTAMP2;
  }
  if (item->type() == Item::COND_ITEM)
  {
    List_iterator_fast<Item> list(
        *static_cast<Item_cond *>(item)->argument_list());
    while (Item *argument= list++)
      if (depends_on_session(thd, argument))
        return true;
    return false;
  }
  if (item->type() != Item::FUNC_ITEM)
    return false;
  auto *function= static_cast<Item_func *>(item);
  for (const char *name :
       {"from_unixtime", "unix_timestamp", "date_format", "time_format",
        "dayname", "monthname", "week", "str_to_date", "convert_tz"})
    if (!strcasecmp(function->func_name(), name))
      return true;
  /* It rounds or cuts, as sql_mode says */
  if ((!strcmp(function->func_name(), "cast_as_datetime") ||
       !strcmp(function->func_name(), "cast_as_time")) &&
      function->decimals < function->arguments()[0]->decimals)
    return true;
  static const uint DEFAULT_INCREMENT= 4;
  if (!strcmp(function->func_name(), "/") &&
      thd->variables.div_precincrement != DEFAULT_INCREMENT)
    return true;
  for (uint i= 0; i < function->argument_count(); i++)
    if (depends_on_session(thd, function->arguments()[i]))
      return true;
  return false;
}

bool is_changing_column(THD *thd, const Field *field)
{
  if (!field->vcol_info || field->stored_in_db())
    return false;
  const auto type= field->real_type();
  Item *expression= field->vcol_info->expr;
  return (field->vcol_info->flags & VCOL_NOT_STRICTLY_DETERMINISTIC) ||
         (thd->variables.sql_mode &
          (MODE_PAD_CHAR_TO_FULL_LENGTH | MODE_NO_UNSIGNED_SUBTRACTION)) ||
         type == MYSQL_TYPE_TIMESTAMP || type == MYSQL_TYPE_TIMESTAMP2 ||
         (field->cmp_type() == TIME_RESULT &&
          field->decimals() < expression->decimals) ||
         depends_on_session(thd, expression);
}

bool hides_row_id(const TABLE *table)
{
  for (Field **field= table->field; *field; field++)
    if ((*field)->field_name.length == 5 &&
        !strncasecmp((*field)->field_name.str, "rowid", 5))
      return true;
  return false;
}

std::string DMLConvertor::key_of(const uchar *row)
{
  if (m_table->s->primary_key == MAX_KEY)
    return {};
  String query;
  query.append(STRING_WITH_LEN("SELECT "));
  const KEY &key= m_table->key_info[m_table->s->primary_key];
  for (uint i= 0; i < key.user_defined_key_parts; i++)
  {
    Field *field= key.key_part[i].field;
    if (i)
      query.append(STRING_WITH_LEN(", "));
    append_row_value(query, field, row);
    query.append(STRING_WITH_LEN(" AS "));
    append_quoted_identifier(query, field->field_name.str,
                             field->field_name.length);
  }
  return std::string(query.ptr(), query.length());
}

void DMLConvertor::append_key_condition(String &query, const Field *field,
                                        const String &value)
{
  std::string column= quote_duckdb_identifier(field->field_name.str,
                                              field->field_name.length);
  std::string text(value.ptr(), value.length());
  if (m_key_rule.weights && has_weights_as_key(field))
  {
    column= weights_of(column, field);
    text= weights_of(text, field);
  }
  else if (m_key_rule.padded && has_padded_key(field))
  {
    /*
      From 'a' to 'a!', which DuckDB finds in the index of the primary key,
      unless the column alone has another condition, too
    */
    const std::string same= "rtrim(" + column + ", ' ') = rtrim(" + text +
                            ", ' ')";
    text= "rtrim(" + text + ", ' ')";
    query.append(column.data(), column.size());
    query.append(STRING_WITH_LEN(" >= "));
    query.append(text.data(), text.size());
    query.append(STRING_WITH_LEN(" AND "));
    query.append(column.data(), column.size());
    query.append(STRING_WITH_LEN(" < "));
    query.append(text.data(), text.size());
    query.append(STRING_WITH_LEN(" || '!' AND ("));
    query.append(same.data(), same.size());
    if (!hides_row_id(m_table))
      query.append(STRING_WITH_LEN(" OR rowid < 0"));
    query.append(STRING_WITH_LEN(")"));
    return;
  }
  query.append(column.data(), column.size());
  query.append(STRING_WITH_LEN(" = "));
  query.append(text.data(), text.size());
}

void DMLConvertor::generate_where_clause(String &query)
{
  if (m_row_id >= 0)
  {
    query.append(STRING_WITH_LEN(" WHERE rowid = "));
    query.append_longlong(m_row_id);
    return;
  }

  std::vector<Field *> fields;
  fill_index_fields_for_where(fields);
  const bool may_be_null=
      m_table->s->primary_key == MAX_KEY || m_row_id == ALL_COLUMNS;
  assert(fields.size());

  if (!fields.size())
    return;

  query.append(STRING_WITH_LEN(" WHERE "));

  for (auto field : fields)
  {
    if (!may_be_null)
    {
      String value;
      append_where_value(value, field);
      append_key_condition(query, field, value);
    }
    else
    {
      const bool text= field->has_charset() && !is_uuid_field(field);
      if (text)
        query.append(STRING_WITH_LEN("encode("));
      append_quoted_identifier(query, field->field_name.str,
                               field->field_name.length);
      if (text)
        query.append(STRING_WITH_LEN("::VARCHAR) IS NOT DISTINCT FROM encode(("));
      else
        query.append(STRING_WITH_LEN(" IS NOT DISTINCT FROM "));
      append_where_value(query, field);
      if (text)
        query.append(STRING_WITH_LEN(")::VARCHAR)"));
    }

    query.append(STRING_WITH_LEN(" AND "));
  }
  query.length(query.length() - sizeof_trailing_and);
}

void InsertConvertor::generate_prefix(String &query)
{
  query.append(STRING_WITH_LEN("INSERT INTO "));
  append_table_name(m_table, query);
}

void InsertConvertor::generate_fields_and_values(String &query)
{
  const std::vector<Field *> fields(m_table->field,
                                    m_table->field + m_table->s->fields);

  if (fields.size())
  {
    query.append(STRING_WITH_LEN(" ("));
    for (auto field : fields)
    {
      append_quoted_identifier(query, field->field_name.str,
                               field->field_name.length);
      query.append(STRING_WITH_LEN(", "));
    }
    query.length(query.length() - sizeof_trailing_comma);
    query.append(STRING_WITH_LEN(")"));
  }

  query.append(STRING_WITH_LEN(" VALUES ("));
  for (auto field : fields)
  {
    append_field_value_to_sql(query, field);
    query.append(STRING_WITH_LEN(", "));
  }
  query.length(query.length() - sizeof_trailing_comma);
  query.append(STRING_WITH_LEN(")"));
}

void UpdateConvertor::generate_prefix(String &query)
{
  query.append(STRING_WITH_LEN("UPDATE "));
  append_table_name(m_table, query);
  query.append(STRING_WITH_LEN(" SET "));
}

void UpdateConvertor::generate_fields_and_values(String &query)
{
  std::vector<Field *> fields;
  get_write_fields(m_table, fields);

  for (auto field : fields)
  {
    append_quoted_identifier(query, field->field_name.str,
                             field->field_name.length);
    query.append(STRING_WITH_LEN(" = "));

    append_field_value_to_sql(query, field);
    query.append(STRING_WITH_LEN(", "));
  }
  query.length(query.length() - sizeof_trailing_comma);
}

void FindKeyConvertor::generate_prefix(String &query)
{
  query.append(STRING_WITH_LEN("SELECT 1 FROM "));
  append_table_name(m_table, query);
}

FindRowConvertor::FindRowConvertor(TABLE *table)
    : DMLConvertor(table, ALL_COLUMNS)
{
  /* Types whose values are the same text in MariaDB and in DuckDB */
  for (Field **field= table->field; *field; field++)
    switch ((*field)->real_type()) {
    case MYSQL_TYPE_TINY:
    case MYSQL_TYPE_SHORT:
    case MYSQL_TYPE_INT24:
    case MYSQL_TYPE_LONG:
    case MYSQL_TYPE_LONGLONG:
    case MYSQL_TYPE_NEWDATE:
    case MYSQL_TYPE_DATETIME2:
      m_fields.push_back(*field);
      break;
    case MYSQL_TYPE_VARCHAR:
      if ((*field)->has_charset())
        m_fields.push_back(*field);
      break;
    default:
      break;
    }
}

void FindRowConvertor::generate_prefix(String &query)
{
  query.append(STRING_WITH_LEN("SELECT rowid FROM "));
  append_table_name(m_table, query);
}

void ReadByKeyConvertor::generate_prefix(String &query)
{
  query.append(STRING_WITH_LEN("SELECT "));
  for (const Field *field : m_fields)
  {
    append_quoted_identifier(query, field->field_name.str,
                             field->field_name.length);
    query.append(STRING_WITH_LEN(", "));
  }
  query.length(query.length() - sizeof_trailing_comma);
  query.append(STRING_WITH_LEN(" FROM "));
  append_table_name(m_table, query);
}

void ReadByKeyConvertor::generate_where_clause(String &query)
{
  for (uint i= 0; i < m_key.user_defined_key_parts; i++)
  {
    Field *field= m_key.key_part[i].field;
    if (i)
      query.append(STRING_WITH_LEN(" AND "));
    else
      query.append(STRING_WITH_LEN(" WHERE "));
    String value;
    append_field_value_to_sql(value, field);
    append_key_condition(query, field, value);
  }
  query.append(STRING_WITH_LEN(" LIMIT 1"));
}

void DeleteConvertor::generate_prefix(String &query)
{
  query.append(STRING_WITH_LEN("DELETE FROM "));
  append_table_name(m_table, query);
}
