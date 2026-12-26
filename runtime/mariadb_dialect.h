#pragma once

#include "duckdb/common/unique_ptr.hpp"
#include "duckdb/common/types/value.hpp"
#include "mariadb_lexical_guard.h" /* mariadb_query_has_lexical_mismatch */

#include <functional>
#include <string>

namespace duckdb
{
class Connection;
class DatabaseInstance;
class SQLStatement;
struct DBConfig;
}

namespace myduck
{

using MariadbUserVariableLookup=
    std::function<duckdb::Value(const std::string &)>;

void register_mariadb_dialect(duckdb::DBConfig &config);
/*
  A function that returns its argument. The dialect puts it around a CAST of
  the query, to tell it from a conversion that DuckDB adds to a comparison.
*/
#define MARIADB_CAST_MARKER "mariadb_cast"

void register_mariadb_dialect_functions(duckdb::DatabaseInstance &db);

duckdb::unique_ptr<duckdb::SQLStatement>
parse_mariadb_statement(duckdb::Connection &connection, const std::string &query,
                        const MariadbUserVariableLookup &lookup);

duckdb::unique_ptr<duckdb::SQLStatement>
parse_mariadb_statement(duckdb::Connection &connection, const std::string &query);

/** The same for one UPDATE or DELETE */
duckdb::unique_ptr<duckdb::SQLStatement>
parse_mariadb_change(duckdb::Connection &connection, const std::string &query);

}
