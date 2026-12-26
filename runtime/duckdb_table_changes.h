#pragma once

#include <cstdint>
#include <string>

#include "duckdb.hpp"

namespace myduck
{

bool has_snapshot(duckdb::Connection &con);

uint64_t replaced_tables();
void note_replaced_table(const std::string &db, const std::string &table);

/** Whether another table has taken its place after this count */
bool replaced_since(const std::string &db, const std::string &table,
                    uint64_t count);

bool changed_by_others(duckdb::Connection &con, const std::string &db,
                       const std::string &table, bool writes,
                       uint64_t replaced_before);

} // namespace myduck
