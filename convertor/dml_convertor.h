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

/**
  A VIRTUAL column whose value depends on who reads it: NOW(), a user variable,
  the time zone for a TIMESTAMP, lc_time_names. DuckDB has the one of the writer.
*/
bool is_changing_column(THD *thd, const Field *field);

/** A column of this name takes the place of DuckDB's row id in a statement */
bool hides_row_id(const TABLE *table);

/** How a key is unique, see has_weights_as_key() and has_padded_key() */
struct KeyRule
{
  bool weights= false;
  bool padded= false;
};

class DMLConvertor : public BaseConvertor
{
public:
  /** Stands for a row id: find the row by the values of all columns */
  static constexpr longlong ALL_COLUMNS= -2;

  /**
    @param row_id  the DuckDB row id of the old row, -1 to find it by its
                   primary key, or ALL_COLUMNS
  */
  DMLConvertor(TABLE *table, longlong row_id= -1)
      : m_table(table), m_row_id(row_id)
  {
  }

  bool check() override { return false; }

  std::string translate() override;

  void set_key_rule(KeyRule rule) { m_key_rule= rule; }

  const TABLE *table() const { return m_table; }

  /** The condition that finds the old row, empty for an INSERT */
  std::string old_row_condition()
  {
    String query;
    generate_where_clause(query);
    return std::string(query.ptr(), query.length());
  }
  /** A query for the primary key of the new row */
  std::string new_key() { return key_of(m_table->record[0]); }
  virtual bool changes_a_row() const { return true; }
  virtual bool adds_a_row() const { return true; }

protected:
  virtual void generate_prefix(String &query)= 0;

  /** column = value */
  void append_key_condition(String &query, const Field *field,
                            const String &value);

  virtual void generate_fields_and_values(String &query) {}

  virtual void generate_where_clause(String &query);

  virtual void append_where_value(String &query, Field *field) {}

  std::string key_of(const uchar *row);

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
  KeyRule m_key_rule;
};

class InsertConvertor : public DMLConvertor
{
public:
  InsertConvertor(TABLE *table, bool flag)
      : DMLConvertor(table), idempotent_flag(flag)
  {
  }

  bool changes_a_row() const override { return false; }

protected:
  void generate_prefix(String &query) override;

  void generate_fields_and_values(String &query) override;

  void generate_where_clause(String &query) override {}

private:
  bool idempotent_flag;
};

/** Looks for a row with the primary key of record[0] */
class FindKeyConvertor : public DMLConvertor
{
public:
  using DMLConvertor::DMLConvertor;

protected:
  void generate_prefix(String &query) override;

  void append_where_value(String &query, Field *field) override
  {
    append_field_value_to_sql(query, field);
  }
};

/* Reads the row whose key equals the one in the record */
class ReadByKeyConvertor : public DMLConvertor
{
public:
  ReadByKeyConvertor(TABLE *table, const KEY &key,
                     const std::vector<Field *> &fields)
      : DMLConvertor(table), m_key(key), m_fields(fields)
  {
  }

protected:
  void generate_prefix(String &query) override;
  void generate_where_clause(String &query) override;

private:
  const KEY &m_key;
  const std::vector<Field *> &m_fields;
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

class DeleteConvertor : public DMLConvertor
{
public:
  DeleteConvertor(TABLE *table, const uchar *old_row, longlong row_id= -1)
      : DMLConvertor(table, row_id), m_old_row(old_row)
  {
  }

  bool adds_a_row() const override { return false; }

protected:
  void generate_prefix(String &query) override;

  void append_where_value(String &query, Field *field) override
  {
    append_row_value(query, field, m_old_row);
  }

private:
  const uchar *m_old_row;
};
