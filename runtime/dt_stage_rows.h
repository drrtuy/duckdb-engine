#pragma once

#include "duckdb.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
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
  std::string key_arena;
  std::vector<std::pair<uint64_t, uint32_t>> key_index;
  bool keys_in_arena= false;
  bool int_encoded= false;

  size_t KeyCount() const { return keys_in_arena ? key_index.size() : keys.size(); }

  std::string_view Key(size_t index) const
  {
    if (!keys_in_arena)
      return std::string_view(keys[index]);
    return std::string_view(key_arena.data() + key_index[index].first, key_index[index].second);
  }
};

}
