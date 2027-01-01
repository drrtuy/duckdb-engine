#ifndef DUCKDB_ROW_CLAIMS_H
#define DUCKDB_ROW_CLAIMS_H

#include "duckdb/common/shared_ptr.hpp"

#include <chrono>
#include <cstdint>
#include <string>

namespace duckdb
{
class ClientContext;
class DatabaseInstance;
}

namespace myduck
{

struct RowOwner;
using RowOwnerRef= duckdb::shared_ptr<RowOwner>;
struct Session;
using SessionRef= duckdb::shared_ptr<Session>;

void register_row_claims(duckdb::DatabaseInstance &db);

bool claim_stored_row(duckdb::ClientContext &context, const std::string &schema,
                      const std::string &table, int64_t row_id, bool keep);

uint64_t table_oid(duckdb::ClientContext &context, const std::string &schema,
                   const std::string &table);

bool claim_table(Session &session, uint64_t table);

void note_changed_row(Session &session, int64_t row_id);

void let_table_go(Session &session);

bool claim_read_rows(Session &session, uint64_t table, const int64_t *ids,
                     size_t count);

bool claim_absent_key(Session &session, uint64_t table, uint64_t key,
                      bool keep);

SessionRef row_claims(duckdb::ClientContext &context);

bool claim_row(Session &session, uint64_t table, int64_t row_id);

bool others_claim_keys(duckdb::ClientContext &context);

RowOwnerRef take_row_blocker(duckdb::ClientContext &context);

bool wait_for_row_owner(const RowOwnerRef &owner,
                        std::chrono::milliseconds limit);

}

#endif
