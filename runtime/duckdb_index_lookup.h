#pragma once

#include "duckdb.hpp"
#include <climits>
#include <string>
#include <vector>

namespace myduck
{

static constexpr unsigned INDEX_SCAN_ROWID= UINT_MAX;

struct Index_scan
{
  std::string schema;
  std::string table;
  std::string index;
  std::vector<unsigned> key_columns;
  std::vector<duckdb::Value> eq;
  duckdb::Value lo;
  duckdb::Value hi;
};

int index_scan(duckdb::ClientContext &context, const Index_scan &scan,
               const std::vector<unsigned> &columns,
               const std::vector<std::string> &column_names,
               duckdb::DataChunk &out);

void column_distinct_counts(duckdb::ClientContext &context,
                            const std::string &schema,
                            const std::string &table,
                            const std::vector<bool> &want,
                            std::vector<unsigned long long> &ndv);

}
