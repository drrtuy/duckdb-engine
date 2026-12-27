#ifndef DUCKDB_AUTOINC_H
#define DUCKDB_AUTOINC_H

#include <atomic>
#include <cstdint>
#include <string>

namespace duckdb
{
class Connection;
}

namespace myduck
{

inline std::atomic<uint64_t> loaded_files{0};

std::string find_autoinc_sequence(duckdb::Connection &con,
                                  const std::string &schema_name,
                                  const std::string &table_name);

std::string current_autoinc_sequence(duckdb::Connection &con,
                                     const std::string &schema_name,
                                     const std::string &table_name);

std::string choose_autoinc_sequence(duckdb::Connection &con,
                                    const std::string &schema_name,
                                    const std::string &table_name,
                                    bool *replace);

std::string drop_autoinc_sequences_query(duckdb::Connection &con,
                                         const std::string &schema_name,
                                         const std::string &table_name,
                                         const std::string &owned_sequence);

} // namespace myduck

#endif
