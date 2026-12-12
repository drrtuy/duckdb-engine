#pragma once

#include "../duckdb_plugin_api.h"

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace myduck
{

struct NativeColumn
{
  std::string name;
  std::string charset;
  bool is_unsigned = false;
  bool primary = false;
};

struct NativeTableMeta
{
  std::string database, table;
  std::vector<NativeColumn> columns;
};

struct NativePlan;

class NativeBatch
{
public:
  NativeBatch();
  ~NativeBatch();
  bool Known(const std::string &database, const std::string &table) const;
  void Describe(NativeTableMeta meta);
  void Forget();
  bool Prepare(const duckdb_cdc_effect *effects, size_t count, bool checksum, unsigned char *flags,
               size_t flag_count, std::string &reason);
  void Inject(const duckdb_cdc_effect *effects, size_t first, size_t last, const unsigned char *flags, unsigned worker,
              uint64_t base, uint64_t generation) const;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}
