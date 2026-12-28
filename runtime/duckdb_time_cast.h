#ifndef DUCKDB_TIME_CAST_H
#define DUCKDB_TIME_CAST_H

#include "duckdb/common/types/time.hpp"
#include <cstdint>
#include <string>

namespace duckdb
{
class DatabaseInstance;
}

namespace myduck
{

constexpr int64_t max_mariadb_time_us=
    ((838LL * 60 + 59) * 60 + 59) * 1000000 + 999999;

std::string long_time_to_text(duckdb::dtime_t time);

void register_mariadb_casts(duckdb::DatabaseInstance &db);

} // namespace myduck

#endif /* DUCKDB_TIME_CAST_H */
