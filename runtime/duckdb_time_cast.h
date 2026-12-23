#ifndef DUCKDB_TIME_CAST_H
#define DUCKDB_TIME_CAST_H

#include <cstdint>

namespace duckdb
{
class DatabaseInstance;
}

namespace myduck
{

constexpr int64_t max_mariadb_time_us=
    ((838LL * 60 + 59) * 60 + 59) * 1000000 + 999999;

void register_mariadb_time_casts(duckdb::DatabaseInstance &db);

} // namespace myduck

#endif /* DUCKDB_TIME_CAST_H */
