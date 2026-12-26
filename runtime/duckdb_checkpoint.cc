#include <my_global.h>

#undef UNKNOWN

#include "duckdb.hpp"
#include "duckdb_checkpoint.h"
#include "duckdb_commit_order.h"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/valid_checker.hpp"
#include "duckdb/storage/checkpoint/checkpoint_options.hpp"
#include "duckdb/storage/storage_manager.hpp"
#include "duckdb/transaction/duck_transaction_manager.hpp"

#include <atomic>
#include <condition_variable>
#include <mutex>

namespace myduck
{

static std::mutex turn_mutex;
static std::condition_variable turn_over;
static std::atomic<bool> turn_taken{false};

CheckpointTurn::CheckpointTurn()
{
  std::lock_guard<std::mutex> guard(turn_mutex);
  m_mine= !turn_taken;
  turn_taken= true;
}

void CheckpointTurn::end()
{
  if (!m_mine)
    return;
  m_mine= false;
  {
    std::lock_guard<std::mutex> guard(turn_mutex);
    turn_taken= false;
  }
  turn_over.notify_all();
}

void let_checkpoint_go_first()
{
  if (!turn_taken.load(std::memory_order_relaxed))
    return;
  std::unique_lock<std::mutex> guard(turn_mutex);
  turn_over.wait_for(guard, LONGEST_CHECKPOINT_TURN,
                     []() { return !turn_taken.load(); });
}

bool try_checkpoint(duckdb::Connection &con, CheckpointTurn *turn)
{
  bool done= false;
  auto &context= *con.context;
  context.RunFunctionInTransaction([&]() {
    auto db= duckdb::DatabaseManager::Get(context).GetDatabase(
        context, duckdb::DatabaseManager::GetDefaultDatabase(context));
    if (!db)
      throw duckdb::InternalException("no default DuckDB database");
    if (duckdb::ValidChecker::IsInvalidated(*db))
      throw duckdb::IOException(
          "%s", duckdb::ValidChecker::InvalidatedMessage(*db));
    auto &manager= duckdb::DuckTransactionManager::Get(*db);
    auto lock= manager.TryGetCheckpointLock();
    if (!lock)
      return;
    if (turn)
      turn->end();
    commit_order.run_checkpoint([&] {
      duckdb::CheckpointOptions options;
      if (manager.GetLastCommit() >= manager.LowestVisibilityBound())
        options.type= duckdb::CheckpointType::CONCURRENT_CHECKPOINT;
      db->GetStorageManager().CreateCheckpoint(context, options);
    });
    done= true;
  });
  return done;
}

} // namespace myduck
