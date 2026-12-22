#include "dt_copy_size.h"

namespace myduck
{
namespace
{
bool FirstRow(duckdb::Connection &connection, const std::string &query, const std::string &table,
              duckdb::unique_ptr<duckdb::DataChunk> &row, std::string &error)
{
  auto result = connection.Query(query);
  if (result->HasError())
  {
    error = table + ": " + result->GetError();
    return false;
  }
  row = result->Fetch();
  if (row && row->size() == 1)
    return true;
  error = table + ": no table size";
  return false;
}
}

bool PersistedTableBytes(duckdb::Connection &connection, const std::string &table, uint64_t &bytes,
                         std::string &error)
{
  const std::string info = "pragma_storage_info(" + duckdb::Value(table).ToSQLString() + ")";
  duckdb::unique_ptr<duckdb::DataChunk> row;
  if (!FirstRow(connection,
                "SELECT (SELECT count(DISTINCT b) FROM (SELECT block_id AS b FROM " + info +
                    " WHERE persistent AND block_id >= 0 UNION ALL SELECT unnest(additional_block_ids) FROM " + info +
                    " WHERE persistent)), "
                    "(SELECT block_size FROM pragma_database_size() WHERE database_name = current_database())",
                table, row, error))
    return false;
  const auto blocks = row->GetValue(0, 0), block_size = row->GetValue(1, 0);
  if (blocks.IsNull() || block_size.IsNull() || block_size.GetValue<int64_t>() < 1)
  {
    error = table + ": no block size";
    return false;
  }
  bytes = uint64_t(blocks.GetValue<int64_t>()) * uint64_t(block_size.GetValue<int64_t>());
  return true;
}

bool LiveRowBytes(duckdb::Connection &connection, const std::string &table, uint64_t live_rows, uint64_t &bytes,
                  std::string &error)
{
  auto shape = connection.Query("SELECT * FROM " + table + " LIMIT 0");
  if (shape->HasError())
  {
    error = table + ": " + shape->GetError();
    return false;
  }
  constexpr uint64_t string_entry_bytes = 16;
  uint64_t row_bytes = 1 + shape->ColumnCount() / 8;
  std::string lengths;
  for (duckdb::idx_t column = 0; column < shape->ColumnCount(); ++column)
  {
    const auto &type = shape->GetTypes()[column];
    if (duckdb::TypeIsConstantSize(type.InternalType()))
    {
      row_bytes += duckdb::GetTypeIdSize(type.InternalType());
      continue;
    }
    const std::string name = duckdb::SQLIdentifier::ToString(shape->ColumnName(column).GetIdentifierName());
    std::string length;
    if (type.id() == duckdb::LogicalTypeId::VARCHAR)
      length = "strlen(" + name + ")";
    else if (type.id() == duckdb::LogicalTypeId::BLOB)
      length = "octet_length(" + name + ")";
    else
    {
      error = table + ": the size of column " + name + " cannot be measured";
      return false;
    }
    row_bytes += string_entry_bytes;
    lengths += (lengths.empty() ? "" : " + ") + ("coalesce(sum(" + length + "), 0)");
  }
  bytes = live_rows * row_bytes;
  if (lengths.empty())
    return true;
  duckdb::unique_ptr<duckdb::DataChunk> row;
  if (!FirstRow(connection, "SELECT CAST(" + lengths + " AS UBIGINT) FROM " + table, table, row, error))
    return false;
  bytes += row->GetValue(0, 0).GetValue<uint64_t>();
  return true;
}

}
