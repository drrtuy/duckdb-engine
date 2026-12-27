#ifndef DUCKDB_MACRO_H
#define DUCKDB_MACRO_H

#include <string>

namespace duckdb
{
class Connection;
}

namespace myduck
{

void create_macro(duckdb::Connection &con, const std::string &name,
                  const std::string &definition);

} // namespace myduck

#endif /* DUCKDB_MACRO_H */
