#pragma once

#include <string>

inline std::string duckdb_string_literal(const char *str, size_t length)
{
  std::string out= "'";
  for (size_t i= 0; i < length; i++)
  {
    if (str[i] == '\'')
      out+= '\'';
    out+= str[i];
  }
  return out + "'";
}

/*
  SQL expression for lower(<str>). DuckDB keeps the case of names and compares
  them case-insensitively, so lowering both sides with its lower() makes the
  comparison independent of the case the user typed.
*/
inline std::string duckdb_lower_literal(const std::string &str)
{
  return "lower(" + duckdb_string_literal(str.data(), str.size()) + ")";
}

inline std::string duckdb_foreign_key_count_query(const std::string &db, const std::string &table)
{
  return "SELECT count(*) FROM duckdb_constraints() WHERE "
         "database_name = current_database() AND constraint_type='FOREIGN KEY' AND lower(schema_name)=" +
         duckdb_lower_literal(db) + " AND (lower(table_name)=" +
         duckdb_lower_literal(table) + " OR lower(referenced_table)=" +
         duckdb_lower_literal(table) + ")";
}
