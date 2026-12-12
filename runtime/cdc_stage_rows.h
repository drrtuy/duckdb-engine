#pragma once

#include "duckdb.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace myduck
{

struct StageRows
{
  uint64_t generation= 0;
  unsigned worker= 0;
  std::vector<duckdb::LogicalType> types;
  std::vector<duckdb::idx_t> pk_columns;
  std::vector<std::string> pk_names;
  std::vector<bool> pk_text;
  std::vector<std::unique_ptr<duckdb::DataChunk>> chunks;
  std::vector<std::string> keys;
};

}
