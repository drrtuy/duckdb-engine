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

#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

class Field;
struct TABLE;

namespace duckdb
{
class Connection;
}

namespace myduck
{

struct KeyColumn
{
  explicit KeyColumn(const Field *field);

  std::string name;
  bool is_text;
};

/** Of the primary key, without them if there is none */
std::vector<KeyColumn> key_columns(const TABLE *table);

std::string list_of(const std::vector<KeyColumn> &keys);
/** A condition for the keys of two tables, text by its bytes */
std::string same_keys(const std::vector<KeyColumn> &keys, const std::string &a,
                      const std::string &b);

/** What a statement is about to do with the rows of a table */
struct RowChange
{
  std::string db, table;
  std::vector<KeyColumn> key;
  /** Rows t that are there change, with this " WHERE ..." or all of them */
  bool changes= false;
  std::string changed;
  /** Rows come, and this is a query for their primary keys */
  bool adds= false;
  std::string added;
};

/**
  SAVEPOINT. DuckDB has none, so ROLLBACK TO puts rows back. Before each change
  the old rows and the new keys go into two temporary tables of the DuckDB
  transaction, with the number of the last savepoint. The oldest entry of a key
  since a savepoint says what was there. A table whose rows cannot be told apart
  by a key is copied as a whole.
*/
class Savepoints
{
public:
  bool are_set() const { return !m_active.empty(); }

  /** @return its number, for the other functions */
  unsigned set();
  /** The later ones go, too */
  bool rollback_to(duckdb::Connection &con, unsigned number,
                   std::string &error);
  /** Its entries stay for the ones before it */
  void release(unsigned number);

  /** Call it before the rows change */
  bool before_change(duckdb::Connection &con, const RowChange &change,
                     std::string &error);

  /** Before COMMIT: temporary tables would stay in the connection */
  bool drop_all(duckdb::Connection &con, std::string &error);

  /** The DuckDB transaction was rolled back with all temporary tables */
  void forget_changes() { m_tables.clear(); }
  void forget_all()
  {
    m_active.clear();
    m_tables.clear();
  }

private:
  struct ChangedTable
  {
    /** With the name of its database */
    std::string name;
    /** Empty if its rows are copied as a whole */
    std::vector<KeyColumn> key;
    std::string old_rows, new_keys;
    /** Used while rows are put back: the oldest entry of each key */
    std::string oldest;
    /** Tables with a FOREIGN KEY to it, and how many are above it */
    bool is_parent= false;
    size_t depth= 0;
    /** The columns of its own FOREIGN KEYs */
    std::vector<std::vector<std::string>> references;
    /** Of whole tables: the savepoint after which each was made, and its name */
    std::vector<std::pair<unsigned, std::string>> copies;
  };

  bool find_table(duckdb::Connection &con, const RowChange &change,
                  ChangedTable *&table, std::string &error);
  bool copy(duckdb::Connection &con, ChangedTable &table, std::string &error);
  bool sort_by_foreign_keys(duckdb::Connection &con, std::string &error);
  bool find_oldest(duckdb::Connection &con, const ChangedTable &table,
                   unsigned number, std::string &error);
  bool remove_new_rows(duckdb::Connection &con, const ChangedTable &table,
                       unsigned number, std::string &error);
  bool insert_old_rows(duckdb::Connection &con, const ChangedTable &table,
                       unsigned number, std::string &error);
  bool set_back_rows(duckdb::Connection &con, const ChangedTable &table,
                     std::string &error);

  bool forget_since(duckdb::Connection &con, ChangedTable &table,
                    unsigned number, std::string &error);

  std::vector<unsigned> m_active;
  /** In the order of their first changes */
  std::vector<ChangedTable> m_tables;
  unsigned m_last_number= 0;
  unsigned m_last_table= 0;
  uint64_t m_last_change= 0;
};

} // namespace myduck
