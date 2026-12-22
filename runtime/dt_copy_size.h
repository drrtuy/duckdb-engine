#pragma once

#include "duckdb.hpp"

#include <cstdint>
#include <string>

namespace myduck
{

bool PersistedTableBytes(duckdb::Connection &connection, const std::string &table, uint64_t &bytes,
                         std::string &error);

bool LiveRowBytes(duckdb::Connection &connection, const std::string &table, uint64_t live_rows, uint64_t &bytes,
                  std::string &error);

}
