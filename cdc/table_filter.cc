#include "table_filter.h"

#include <stdexcept>

namespace myduck::cdc
{
namespace
{
void Require(bool ok, const char *message)
{
  if (!ok) throw std::runtime_error(std::string("CDC table filter: ") + message);
}

std::string Fold(std::string name)
{
  for (char &c : name)
  {
    Require(static_cast<unsigned char>(c) < 128, "non-ASCII case folding is unsupported");
    if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
  }
  return name;
}

void Identifier(const std::string &name)
{
  Require(!name.empty() && name.size() <= 64, "identifier length must be 1..64 bytes");
  for (unsigned char c : name)
    Require((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '_' || c == '$',
            "rules require unquoted ASCII identifiers");
}
}

std::string TableSelection::Normalize(const std::string &name) const
{
  return case_mode ? Fold(name) : name;
}

TableSelection::TableSelection(const std::string &allowlist, unsigned lower_case_table_names)
    : case_mode(lower_case_table_names)
{
  Require(case_mode <= 2, "invalid lower_case_table_names");
  Require(!allowlist.empty() && allowlist.size() <= 65536, "allowlist length must be 1..65536 bytes");
  size_t begin= 0;
  while (true)
  {
    auto end= allowlist.find(',', begin);
    auto rule= allowlist.substr(begin, end == std::string::npos ? end : end - begin);
    auto first= rule.find_first_not_of(" \t\r\n\v\f");
    Require(first != std::string::npos, "empty rule");
    rule= rule.substr(first, rule.find_last_not_of(" \t\r\n\v\f") - first + 1);
    auto dot= rule.find('.');
    Require(dot != std::string::npos, "rule must be database.table or database.*");
    auto database= rule.substr(0, dot);
    auto table= rule.substr(dot + 1);
    Identifier(database);
    if (table != "*") Identifier(table);
    auto lower= Fold(database);
    Require(lower != "mysql" && lower != "information_schema" && lower != "performance_schema" &&
            lower != "sys" && lower != "_duckdb_cdc", "reserved database");
    auto &tables= rules[Normalize(database)];
    if (table == "*") tables.clear();
    if (!tables.count("*")) tables.insert(Normalize(table));
    if (end == std::string::npos) break;
    begin= end + 1;
  }
  canonical= "table-filter-v1:" + std::to_string(case_mode) + ":";
  bool first= true;
  for (const auto &entry : rules)
    for (const auto &table : entry.second)
    {
      if (!first) canonical += ',';
      canonical += entry.first + "." + table;
      first= false;
    }
}

bool TableSelection::Matches(const TableKey &table) const
{
  Require(!table.database.empty() && !table.table.empty() &&
          table.database.find('\0') == std::string::npos && table.table.find('\0') == std::string::npos,
          "invalid table metadata");
  auto found= rules.find(Normalize(table.database));
  return found != rules.end() &&
         (found->second.count("*") || found->second.count(Normalize(table.table)));
}

}
