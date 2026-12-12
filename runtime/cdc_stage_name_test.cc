#include "cdc_stage.h"

#include <iostream>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

int main()
{
  const std::vector<std::pair<std::string, std::string>> tables= {
      {"d", "q_stg1_0_r"}, {"d_stg1_0_q", "r"}, {"a", "x_stg3_0_y"}, {"a_stg3_0_x", "y"},
      {"a_b", "c"},        {"a", "b_c"},        {"2_a", "b"},          {"2", "a_b"},
      {"", "1_0_x"},       {"x", ""}};
  std::set<std::string> names;
  for (unsigned worker= 0; worker < 3; worker++)
    for (uint64_t generation : {1, 3, 10, 13})
      for (const auto &table : tables)
        if (!names.insert(myduck::CdcStage::TableName(table.first, table.second, generation, worker)).second)
          throw std::runtime_error("stage table name collision: " + table.first + "." + table.second +
                                   " generation " + std::to_string(generation) + " worker " +
                                   std::to_string(worker));
  std::cout << "stage table names are unique (" << names.size() << ")\n";
  return 0;
}
