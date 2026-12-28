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

#pragma once

#include "ddl_convertor.h"

void append_field_value_to_sql(String &target_str, Field *field);

/** CHAR has no trailing spaces in DuckDB, also with PAD_CHAR_TO_FULL_LENGTH */
void trim_char(const Field *field, String &value);

/** A column of this name takes the place of DuckDB's row id in a statement */
bool hides_row_id(const TABLE *table);

bool has_inet_column(const TABLE *table);

bool names_rows_by_id(const TABLE *table);

class DMLConvertor : public BaseConvertor
{
public:
  /**
    @param row_id  the DuckDB row id of the old row, -1 to find it by its
                   primary key
  */
  DMLConvertor(TABLE *table, longlong row_id= -1)
      : m_table(table), m_row_id(row_id)
  {
  }

  bool check() override { return false; }

  std::string translate() override;

protected:
  virtual void generate_prefix(String &query)= 0;

  virtual void generate_fields_and_values(String &query) {}

  virtual void generate_where_clause(String &query);

  virtual void append_where_value(String &query, Field *field) {}

  void append_row_value(String &query, Field *field, const uchar *row)
  {
    const my_ptrdiff_t offset= row - m_table->record[0];
    field->move_field_offset(offset);
    append_field_value_to_sql(query, field);
    field->move_field_offset(-offset);
  }

  virtual void fill_index_fields_for_where(std::vector<Field *> &fields);

  TABLE *m_table;
  longlong m_row_id;
};

class InsertConvertor : public DMLConvertor
{
public:
  InsertConvertor(TABLE *table, bool flag)
      : DMLConvertor(table), idempotent_flag(flag)
  {
  }

protected:
  void generate_prefix(String &query) override;

  void generate_fields_and_values(String &query) override;

  void generate_where_clause(String &query) override {}

private:
  bool idempotent_flag;
};

class UpdateConvertor : public DMLConvertor
{
public:
  UpdateConvertor(TABLE *table, const uchar *old_row, longlong row_id= -1)
      : DMLConvertor(table, row_id), m_old_row(old_row)
  {
  }

protected:
  void generate_prefix(String &query) override;

  void generate_fields_and_values(String &query) override;

  void append_where_value(String &query, Field *field) override
  {
    append_row_value(query, field, m_old_row);
  }

private:
  const uchar *m_old_row;
};

/** Row ids of the rows that have the values of record[0] in some columns */
class FindRowConvertor : public DMLConvertor
{
public:
  FindRowConvertor(TABLE *table);

  bool compares_a_column() const { return !m_fields.empty(); }
  bool compares_all_columns() const
  {
    return m_fields.size() == m_table->s->fields;
  }

protected:
  void generate_prefix(String &query) override;

  void append_where_value(String &query, Field *field) override
  {
    append_row_value(query, field, m_table->record[0]);
  }

  void fill_index_fields_for_where(std::vector<Field *> &fields) override
  {
    fields= m_fields;
  }

private:
  std::vector<Field *> m_fields;
};

class ReadByKeyConvertor : public DMLConvertor
{
public:
  ReadByKeyConvertor(TABLE *table, const KEY &key,
                     const std::vector<Field *> &fields, bool row_id)
      : DMLConvertor(table), m_key(key), m_fields(fields),
        m_select_row_id(row_id)
  {
  }

protected:
  void generate_prefix(String &query) override;
  void generate_where_clause(String &query) override;

private:
  const KEY &m_key;
  const std::vector<Field *> &m_fields;
  const bool m_select_row_id;
};

class DeleteConvertor : public DMLConvertor
{
public:
  DeleteConvertor(TABLE *table, const uchar *old_row, longlong row_id= -1)
      : DMLConvertor(table, row_id), m_old_row(old_row)
  {
  }

protected:
  void generate_prefix(String &query) override;

  void append_where_value(String &query, Field *field) override
  {
    append_row_value(query, field, m_old_row);
  }

private:
  const uchar *m_old_row;
};
