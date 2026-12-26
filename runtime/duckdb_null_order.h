#ifndef DUCKDB_NULL_ORDER_H
#define DUCKDB_NULL_ORDER_H

namespace duckdb
{
class DatabaseInstance;
}

namespace myduck
{

void register_null_order_optimizer(duckdb::DatabaseInstance &db);

} // namespace myduck

#endif /* DUCKDB_NULL_ORDER_H */
