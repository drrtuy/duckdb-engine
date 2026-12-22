#pragma once

#include <cstdint>
#include <memory>
#include <string>

namespace duckdb
{
class Connection;
}

namespace myduck
{

struct StageRows;

class CdcStage
{
public:
  static void SetWorker(bool active, unsigned worker, uint64_t base,
                        uint64_t generation);
  static bool Active();
  static bool MergeRequested();
  static uint64_t NextRow();
  static unsigned Worker();
  static uint64_t Generation();
  static std::string TableName(const std::string &schema, const std::string &table,
                               uint64_t generation, unsigned worker)
  {
    return std::to_string(generation) + "_" + std::to_string(worker) + "_" + std::to_string(schema.size()) + "_" +
           schema + "_" + table;
  }
  static void RequestMerge(uint64_t first, uint64_t last);
  static bool TakeMerge(uint64_t &first, uint64_t &last);
  static void Register(uint64_t generation, const std::string &schema, const std::string &table,
                       const std::string &stage_table,
                       const std::string &pk_list,
                       const std::string &col_list);
  static void RegisterRows(uint64_t generation, const std::string &schema, const std::string &table,
                           const std::string &pk_list, const std::string &col_list,
                           std::shared_ptr<StageRows> rows);
  static bool Merge(duckdb::Connection &connection, uint64_t first,
                    uint64_t last, std::string &error);
  static bool Clear(uint64_t first, uint64_t last, std::string &error);
  static bool ClearAll(std::string &error);
  static void RetainBegin(const std::string &schema, const std::string &table,
                          const std::string &keys_table);
  static bool RetainRotate(const std::string &keys_table, std::string &previous,
                           bool &filled, std::string &pk_list, uint64_t &rows);
  static bool RetainPeek(std::string &keys_table, bool &filled, std::string &pk_list,
                         uint64_t &rows);
  static void RetainEnd();
  static void RetainBreak(const std::string &schema, const std::string &table);
  static void RetainRelease(const std::string &keys_table, uint64_t rows);
};

}
