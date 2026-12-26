#ifndef DUCKDB_FOREIGN_KEY_TABLES_H
#define DUCKDB_FOREIGN_KEY_TABLES_H

#include <map>
#include <string>
#include <vector>

namespace duckdb
{
class Connection;
}

namespace myduck
{

/*
  DuckDB cannot drop, rename or change a table that a FOREIGN KEY references,
  nor a FOREIGN KEY itself. A table copy therefore creates the tables that
  depend on the changed one again, with their rows. All functions may throw.
*/

std::string key_index(duckdb::Connection &con, const std::string &db,
                      const std::string &table);
bool has_primary_key(duckdb::Connection &con, const std::string &db,
                     const std::string &table);

/** Whether the table is the child or the parent of a FOREIGN KEY */
bool has_foreign_keys(duckdb::Connection &con, const std::string &db,
                      const std::string &table);

std::vector<std::string> parents_of(duckdb::Connection &con,
                                    const std::string &db,
                                    const std::string &table);

/** Tables that reference this one, also through other tables */
std::vector<std::string> dependent_tables(duckdb::Connection &con,
                                          const std::string &db,
                                          const std::string &table);

/** Tables that replace_table() changes, without the table itself, sorted */
std::vector<std::string> changed_with_table(duckdb::Connection &con,
                                            const std::string &db,
                                            const std::string &table);

/** The columns of the table that its own (as_child) or other keys use */
std::vector<std::string> foreign_key_columns(duckdb::Connection &con,
                                             const std::string &db,
                                             const std::string &table,
                                             bool as_child);

/**
  Note in the copy which FOREIGN KEYs it gets when it replaces the table.
  @param new_names  the new name of each renamed column, by its old name in
                    lower case
*/
void note_foreign_keys(duckdb::Connection &con, const std::string &db,
                       const std::string &table, const std::string &copy,
                       const std::map<std::string, std::string> &new_names);

bool has_noted_foreign_keys(duckdb::Connection &con, const std::string &db,
                            const std::string &copy);

/** Put the copy in the place of the table, in the open transaction */
void replace_table(duckdb::Connection &con, const std::string &db,
                   const std::string &table, const std::string &copy);

} // namespace myduck

#endif
