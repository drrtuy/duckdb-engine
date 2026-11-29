#pragma once

#include <map>
#include <set>
#include <string>

namespace myduck::cdc
{

struct TableKey
{
  std::string database;
  std::string table;
};

class TableSelection
{
  unsigned case_mode;
  std::map<std::string, std::set<std::string>> rules;
  std::string canonical;

  std::string Normalize(const std::string &name) const;

public:
  TableSelection(const std::string &allowlist, unsigned lower_case_table_names);
  bool Matches(const TableKey &table) const;
  unsigned CaseMode() const { return case_mode; }
  const std::string &Canonical() const { return canonical; }
};

}
