#pragma once

#include <string>

namespace myduck::cdc
{

class TableSelection;

struct DdlPlan
{
  std::string sql;
  std::string operation;
  std::string table;
  std::string new_table;
  std::string database;
  std::string new_database;
  bool selected = true;
};

DdlPlan PlanDdl(const std::string &query, const std::string &default_database,
                const std::string &allowed_database);
DdlPlan PlanFilteredDdl(const std::string &query, const std::string &default_database,
                        const TableSelection &selection);

}
