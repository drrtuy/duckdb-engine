#pragma once

#include <shared_mutex>
#include <vector>

#include "duckdb.hpp"
#include "duckdb/storage/data_table.hpp"

namespace myduck
{

/** Whether the transaction has inserted child rows */
bool refers_to_parents(duckdb::ClientContext &context);
/** Whether it has deleted some. A changed foreign key is a DELETE, too. */
bool frees_parents(duckdb::ClientContext &context);
void note_deleted_rows(duckdb::ClientContext &context,
                       const duckdb::DuckTableEntry &table);

std::shared_lock<std::shared_mutex> keep_parent_claims();

duckdb::shared_ptr<duckdb::ClientContextState>
own_parent_claims(duckdb::ClientContext &context);

bool claimed_by_others(const duckdb::ClientContextState *own,
                       duckdb::DataTable &parent,
                       const std::vector<duckdb::row_t> &ids);

} // namespace myduck
