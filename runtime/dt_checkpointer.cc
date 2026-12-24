#include <my_global.h>
#include "duckdb_commit_order.h"
#include "log.h"
#include "dt_checkpointer.h"
#include "dt_copy_size.h"
#include "dt_stage.h"
#include "duckdb_manager.h"
#include "duckdb/main/appender.hpp"
#include "duckdb/main/query_result_stream.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/storage/storage_info.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/transaction/duck_transaction.hpp"
#include "duckdb/transaction/duck_transaction_manager.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <set>
#include <stdexcept>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace myduck
{

namespace
{

using HasOtherPointer = bool (duckdb::DuckTransactionManager::*)(duckdb::DuckTransaction &);
using LockPointer = duckdb::mutex duckdb::DuckTransactionManager::*;

template <typename Tag, typename Pointer, Pointer Member>
struct Reach
{
  friend Pointer Take(Tag) { return Member; }
};

struct HasOtherTag
{
  friend HasOtherPointer Take(HasOtherTag);
};

struct LockTag
{
  friend LockPointer Take(LockTag);
};

template struct Reach<HasOtherTag, HasOtherPointer, &duckdb::DuckTransactionManager::HasOtherTransactions>;
template struct Reach<LockTag, LockPointer, &duckdb::DuckTransactionManager::transaction_lock>;

bool OldestSnapshot(duckdb::ClientContext &context)
{
  bool oldest = false;
  context.RunFunctionInTransaction([&] {
    auto &catalog = duckdb::Catalog::GetCatalog(context, duckdb::Identifier::InvalidCatalog());
    auto &own = duckdb::DuckTransaction::Get(context, catalog);
    oldest = duckdb::DuckTransactionManager::Get(catalog.GetAttached()).LowestVisibilityBound() ==
             own.GetSnapshotView().visibility_bound;
  });
  return oldest;
}

bool OtherTransactions(duckdb::ClientContext &context)
{
  bool other = true;
  context.RunFunctionInTransaction([&] {
    auto &catalog = duckdb::Catalog::GetCatalog(context, duckdb::Identifier::InvalidCatalog());
    auto &own = duckdb::DuckTransaction::Get(context, catalog);
    auto &manager = duckdb::DuckTransactionManager::Get(catalog.GetAttached());
    std::lock_guard<std::mutex> guard(manager.*Take(LockTag{}));
    other = (manager.*Take(HasOtherTag{}))(own);
  });
  return other;
}

#ifdef DUCKDB_CDC_TEST_HOOKS
void PauseForTest(const char *variable)
{
  const char *path = std::getenv(variable);
  if (!path || !*path || access(path, F_OK) != 0) return;
  const std::string marker = std::string(path) + ".reached";
  const int descriptor = open(marker.c_str(), O_CREAT | O_WRONLY, 0644);
  if (descriptor >= 0) close(descriptor);
  for (int i = 0; i < 200 && access(path, F_OK) == 0; ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  unlink(marker.c_str());
}

struct WindowTimer
{
  std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
  ~WindowTimer()
  {
    sql_print_information("DuckDB CDC test: position compaction commit window %lld us",
                          static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(
                              std::chrono::steady_clock::now() - start).count()));
  }
};

bool SelfTestBroken()
{
  return std::getenv("DUCKDB_CDC_TEST_SELFTEST_FAIL") != nullptr;
}

bool HolderBroken()
{
  return std::getenv("DUCKDB_CDC_TEST_HOLDER_FAIL") != nullptr;
}

bool FailForTest(const char *variable)
{
  const char *path = std::getenv(variable);
  return path && *path && access(path, F_OK) == 0;
}
#else
void PauseForTest(const char *) {}

struct WindowTimer
{
  WindowTimer() {}
};

bool SelfTestBroken()
{
  return false;
}

bool HolderBroken()
{
  return false;
}

bool FailForTest(const char *)
{
  return false;
}
#endif

bool TransactionCheckWorks()
{
  try
  {
    auto first = DuckdbManager::CreateConnection();
    auto second = DuckdbManager::CreateConnection();
    if (!first || !second) return false;
    const std::string read = "SELECT count(*) FROM duckdb_tables()";
    first->Query("BEGIN TRANSACTION");
    first->Query(read);
    second->Query("BEGIN TRANSACTION");
    second->Query(read);
    const bool seen = OtherTransactions(*second->context);
    second->Query("ROLLBACK");
    first->Query("ROLLBACK");
    return seen && !SelfTestBroken();
  }
  catch (...)
  {
    return false;
  }
}

bool CompactionUsable()
{
  static const bool usable = [] {
    const bool works = TransactionCheckWorks();
    if (!works)
      sql_print_error("DuckDB CDC: the active transaction check of the position table compaction does not "
                      "work with this DuckDB, the compaction is disabled");
    return works;
  }();
  return usable;
}

}

static bool EnsureHolder(std::string &error, bool &ready)
{
  ready = false;
  if (HolderBroken())
  {
    error = "injected holder failure";
    return false;
  }
  try
  {
    auto connection = DuckdbManager::CreateConnection();
    if (!connection)
    {
      error = "DuckDB connection unavailable";
      return false;
    }
    auto listed = connection->Query("SELECT 1 FROM duckdb_tables() WHERE database_name = current_database() "
                                    "AND schema_name = 'main' AND table_name = 'cdc_checkpoint_holder'");
    if (listed->HasError())
    {
      error = listed->GetError();
      return false;
    }
    auto chunk = listed->Fetch();
    if (chunk && chunk->size() > 0)
    {
      ready = true;
      return true;
    }
    auto begun = connection->Query("BEGIN TRANSACTION");
    if (begun->HasError())
    {
      error = begun->GetError();
      return false;
    }
    if (!OldestSnapshot(*connection->context))
    {
      connection->Query("ROLLBACK");
      return true;
    }
    auto created = connection->Query("CREATE TABLE IF NOT EXISTS main.cdc_checkpoint_holder(i INTEGER)");
    if (created->HasError())
    {
      error = created->GetError();
      connection->Query("ROLLBACK");
      return false;
    }
    PauseForTest("DUCKDB_CDC_TEST_HOLDER_PAUSE");
    if (OtherTransactions(*connection->context))
    {
      connection->Query("ROLLBACK");
      return true;
    }
    auto committed = connection->Query("COMMIT");
    if (committed->HasError())
    {
      error = committed->GetError();
      return false;
    }
    ready = true;
    return true;
  }
  catch (const std::exception &e)
  {
    error = e.what();
    return false;
  }
  catch (...)
  {
    error = "unknown exception";
    return false;
  }
}

Checkpointer::Checkpointer(std::string wal_path, uint64_t wal_bytes,
                           std::function<void(const CheckpointResult &)> report,
                           uint32_t vacuum_every,
                           std::function<void(const CheckpointResult &)> vacuum_report,
                           std::string swap_schema, uint32_t min_dead_percent,
                           uint64_t max_table_rows, const OnlineCompaction *online,
                           uint64_t max_interval_ms)
    : wal_path_(std::move(wal_path)), wal_bytes_(wal_bytes), report_(std::move(report)),
      vacuum_every_(vacuum_every == 1 ? 2 : vacuum_every), vacuum_report_(std::move(vacuum_report)),
      swap_schema_(std::move(swap_schema)), min_dead_percent_(min_dead_percent),
      max_table_rows_(max_table_rows)
{
  max_interval_ms_ = max_interval_ms;
  std::string error;
  bool ready;
  if (!EnsureHolder(error, ready))
    sql_print_warning("DuckDB CDC: cannot create the checkpoint holder table: %s", error.c_str());
  if (online && vacuum_every && !swap_schema_.empty())
  {
    online_ = true;
    online_every_ = vacuum_every == 1 ? 2 : vacuum_every;
    copy_rows_per_sec_ = online->copy_rows_per_sec;
    compaction_report_ = online->report;
  }
  thread_ = std::thread([this] { Loop(); });
  if (online_)
    compactor_ = std::thread([this] { Compact(); });
}

Checkpointer::~Checkpointer()
{
  std::shared_ptr<duckdb::Connection> running;
  {
    std::lock_guard<std::mutex> guard(mutex_);
    stopping_ = true;
    running = online_connection_;
  }
  try
  {
    if (running)
      running->Interrupt();
  }
  catch (...)
  {
  }
  wake_.notify_all();
  if (thread_.joinable())
    thread_.join();
  if (compactor_.joinable())
    compactor_.join();
  DisownCopy();
  if (online_)
  {
    try
    {
      CdcStage::RetainEnd();
    }
    catch (...)
    {
    }
  }
}

bool Checkpointer::WalReached() const
{
  struct stat st;
  return stat(wal_path_.c_str(), &st) == 0 && static_cast<uint64_t>(st.st_size) >= wal_bytes_;
}

bool Checkpointer::CheckpointDue() const
{
  if (WalReached()) return true;
  if (!max_interval_ms_) return false;
  struct stat st;
  if (stat(wal_path_.c_str(), &st) != 0 || st.st_size == 0) return false;
  return std::chrono::steady_clock::now() - last_checkpoint_ >= std::chrono::milliseconds(max_interval_ms_);
}

void Checkpointer::Loop()
{
  std::unique_lock<std::mutex> guard(mutex_);
  while (!stopping_)
  {
    wake_.wait_for(guard, std::chrono::milliseconds(200));
    if (stopping_) break;
    if (!CheckpointDue()) continue;
    if (vacuum_every_ && !online_ && (completed_ + 1) % vacuum_every_ == 0)
    {
      vacuum_due_ = true;
      wake_.wait(guard, [this] { return stopping_ || !vacuum_due_; });
      continue;
    }
    guard.unlock();
    CheckpointResult result = CheckpointOnce();
    report_(result);
    guard.lock();
    last_checkpoint_ = std::chrono::steady_clock::now();
    if (!result.failed)
    {
      ++completed_;
      wake_.notify_all();
    }
    if (result.failed)
      wake_.wait_for(guard, std::chrono::seconds(1), [this] { return stopping_; });
  }
}

CheckpointResult Checkpointer::CheckpointOnce()
{
  CheckpointResult result;
  auto started = std::chrono::steady_clock::now();
  try
  {
    std::string holder_error;
    bool ready;
    EnsureHolder(holder_error, ready);
    decltype(DuckdbManager::CreateConnection()) holder;
    if (ready)
    {
      holder = DuckdbManager::CreateConnection();
      if (!holder)
        holder_error = "DuckDB connection unavailable";
      else
      {
        auto begun = holder->Query("BEGIN TRANSACTION");
        if (begun->HasError())
          holder_error = begun->GetError();
        else
        {
          auto inserted = holder->Query("INSERT INTO main.cdc_checkpoint_holder VALUES (1)");
          if (inserted->HasError()) holder_error = inserted->GetError();
        }
      }
    }
    auto connection = DuckdbManager::CreateConnection();
    if (!connection)
      throw std::runtime_error("DuckDB connection unavailable");
    duckdb::unique_ptr<duckdb::QueryResult> query;
    commit_order.run_checkpoint([&] { query = connection->Query("CHECKPOINT"); });
    if (holder) holder->Query("ROLLBACK");
    if (!holder_error.empty())
    {
      result.failed = true;
      result.error = holder_error;
    }
    else if (query->HasError())
    {
      result.failed = true;
      result.error = query->GetError();
    }
  }
  catch (const std::exception &error)
  {
    result.failed = true;
    result.error = error.what();
  }
  catch (...)
  {
    result.failed = true;
    result.error = "unknown exception";
  }
  result.microseconds = std::chrono::duration_cast<std::chrono::microseconds>(
      std::chrono::steady_clock::now() - started).count();
  return result;
}

static std::string QuoteName(const std::string &name)
{
  std::string quoted = "\"";
  for (char c : name)
  {
    if (c == '"') quoted += '"';
    quoted += c;
  }
  return quoted + "\"";
}

static std::string QuoteText(const std::string &text)
{
  std::string quoted = "'";
  for (char c : text)
  {
    if (c == '\'') quoted += '\'';
    quoted += c;
  }
  return quoted + "'";
}

uint64_t Checkpointer::FreeBytes()
{
#ifdef DUCKDB_CDC_TEST_HOOKS
  if (const char *path = std::getenv("DUCKDB_CDC_TEST_FREE_BYTES"))
  {
    unsigned long long bytes = 0;
    if (FILE *file = std::fopen(path, "r"))
    {
      if (std::fscanf(file, "%llu", &bytes) != 1) bytes = 0;
      std::fclose(file);
    }
    return bytes;
  }
#endif
  const auto slash = wal_path_.rfind('/');
  const std::string directory = slash == std::string::npos ? "." : slash ? wal_path_.substr(0, slash) : "/";
  struct statvfs st;
  if (statvfs(directory.c_str(), &st) != 0)
  {
    if (!free_warned_)
      sql_print_warning("DuckDB CDC: cannot read the free disk space of %s, table compaction is skipped",
                        directory.c_str());
    free_warned_ = true;
    return 0;
  }
  free_warned_ = false;
  return uint64_t(st.f_bavail) * st.f_frsize;
}

void Checkpointer::NoteSwapFailure(const std::string &table)
{
  auto &failed = swap_failures_[table];
  failed.first = std::min<uint32_t>(failed.first + 1, 6);
  failed.second = swap_rounds_ + (uint64_t(1) << failed.first);
}

static constexpr uint64_t copy_chunk_rows = 245760;
static constexpr uint64_t copy_commit_rows = DEFAULT_ROW_GROUP_SIZE;
static uint64_t CopyCommitBytes()
{
#ifdef DUCKDB_CDC_TEST_HOOKS
  if (const char *value = std::getenv("DUCKDB_CDC_TEST_COPY_COMMIT_BYTES"))
    return std::strtoull(value, nullptr, 10);
#endif
  return uint64_t(128) << 20;
}

bool Checkpointer::CopyFits(const std::string &table, uint64_t live, uint64_t free_bytes, uint64_t &needed,
                            bool &measured, std::string &error)
{
  needed = 0;
  measured = false;
  if (!live) return free_bytes != 0;
  auto connection = DuckdbManager::CreateConnection();
  if (!connection)
  {
    error = table + ": DuckDB connection unavailable";
    return false;
  }
  const std::string name = QuoteName(swap_schema_) + "." + QuoteName(table);
  uint64_t persisted_bytes = 0, wal_bytes = 0;
  if (!PersistedTableBytes(*connection, name, persisted_bytes, error)) return false;
  std::string wal_error;
  if (!VacuumWalBytes(wal_path_, wal_bytes, wal_error))
  {
    error = table + ": " + wal_error;
    return false;
  }
  const uint64_t stored_bytes = persisted_bytes + wal_bytes;
  const bool small = live < DEFAULT_ROW_GROUP_SIZE;
  needed = VacuumCopySpace(stored_bytes, 0);
  if (!free_bytes) return false;
  if (!online_ && !small && stored_bytes && needed <= free_bytes) return true;
  measured = true;
  if (online_)
  {
    std::lock_guard<std::mutex> guard(mutex_);
    if (stopping_)
    {
      error = "stopping";
      return false;
    }
    online_connection_ = connection;
  }
  uint64_t live_bytes = 0;
  const bool known = LiveRowBytes(*connection, name, live, live_bytes, error);
  if (online_)
  {
    std::lock_guard<std::mutex> guard(mutex_);
    online_connection_.reset();
  }
  if (!known) return false;
  uint64_t logged_bytes = 0;
  if (small)
    logged_bytes = live_bytes;
  else if (online_)
    logged_bytes = VacuumOnlineCopyLogBytes(live, live_bytes, copy_commit_rows, CopyCommitBytes());
  needed = VacuumCopySpace(stored_bytes ? std::min(live_bytes, stored_bytes) : live_bytes, logged_bytes);
  return needed <= free_bytes;
}

static const char copy_marker[] = "duckdb_cdc online compaction copy";

bool Checkpointer::PickTable(std::string &name, std::string &body, uint64_t &oid, std::string &sql_text,
                             std::string &error)
{
  static const std::string kSuffix = "__cdc_compact";
  auto connection = DuckdbManager::CreateConnection();
  if (!connection)
  {
    error = "DuckDB connection unavailable";
    return false;
  }
  DropLeftoverCopies(*connection);
  auto listed = connection->Query(
      "SELECT table_name, sql, estimated_size, table_oid, table_oid IN (SELECT table_oid FROM duckdb_columns() "
      "WHERE database_name = current_database() AND lower(column_name) = 'rowid') "
      "FROM duckdb_tables() WHERE database_name = current_database() "
      "AND schema_name = " + QuoteText(swap_schema_) + " AND NOT temporary AND NOT internal "
      "AND table_oid NOT IN (SELECT table_oid FROM duckdb_indexes() WHERE database_name = current_database()) "
      "ORDER BY table_name");
  if (listed->HasError())
  {
    error = listed->GetError();
    return false;
  }
  std::vector<std::tuple<std::string, std::string, uint64_t, uint64_t>> tables;
  std::set<std::string> present, hides_row_id;
  while (auto chunk = listed->Fetch())
    for (duckdb::idx_t row = 0; row < chunk->size(); ++row)
    {
      present.insert(chunk->GetValue(0, row).ToString());
      if (chunk->GetValue(4, row).GetValue<bool>()) hides_row_id.insert(chunk->GetValue(0, row).ToString());
      tables.emplace_back(chunk->GetValue(0, row).ToString(), chunk->GetValue(1, row).ToString(),
                          chunk->GetValue(2, row).GetValue<int64_t>(), chunk->GetValue(3, row).GetValue<int64_t>());
    }
  for (auto warned = size_warned_.begin(); warned != size_warned_.end();)
    warned = present.count(warned->first) ? std::next(warned) : size_warned_.erase(warned);
  const std::string schema = duckdb::SQLIdentifier::ToString(swap_schema_);
  struct Candidate
  {
    double dead;
    std::string name, body, sql;
    uint64_t live, oid;
  };
  std::vector<Candidate> candidates;
  std::string first_error;
  for (const auto &table : tables)
  {
    const std::string &table_name = std::get<0>(table);
    const uint64_t stored = std::get<2>(table);
    if (!VacuumCountable(stored, max_table_rows_)) continue;
    if (table_name.size() >= kSuffix.size() &&
        table_name.compare(table_name.size() - kSuffix.size(), kSuffix.size(), kSuffix) == 0)
      continue;
    if (present.count(table_name + kSuffix)) continue;
    auto failed = swap_failures_.find(table_name);
    if (failed != swap_failures_.end() && failed->second.second > swap_rounds_) continue;
    const std::string prefix = "CREATE TABLE " + schema + "." + duckdb::SQLIdentifier::ToString(table_name);
    const std::string &sql = std::get<1>(table);
    if (sql.compare(0, prefix.size(), prefix) != 0 || sql.size() <= prefix.size() || sql[prefix.size()] != '(')
      continue;
    auto counted = connection->Query("SELECT count(*) FROM " + QuoteName(swap_schema_) + "." + QuoteName(table_name));
    auto counted_chunk = counted->HasError() ? nullptr : counted->Fetch();
    if (!counted_chunk || counted_chunk->size() != 1)
    {
      if (first_error.empty())
        first_error = table_name + ": " + (counted->HasError() ? counted->GetError() : std::string("no row count"));
      NoteSwapFailure(table_name);
      continue;
    }
    const uint64_t live = counted_chunk->GetValue(0, 0).GetValue<int64_t>();
    if (!VacuumDeadEnough(stored, live, min_dead_percent_)) continue;
    const double dead = double(stored - live) / double(stored);
    candidates.push_back({dead, table_name, sql.substr(prefix.size()), sql, live, std::get<3>(table)});
  }
  std::stable_sort(candidates.begin(), candidates.end(),
                   [](const Candidate &a, const Candidate &b) { return a.dead > b.dead; });
  const uint64_t free_bytes = FreeBytes();
  for (const auto &candidate : candidates)
  {
    /* CopyTable() reads by the row id, which such a column hides */
    if (online_ && hides_row_id.count(candidate.name))
    {
      if (row_id_warned_.insert(candidate.name).second)
        sql_print_warning("DuckDB DT: table %s is not compacted online, it has a column named rowid",
                          candidate.name.c_str());
      continue;
    }
    uint64_t needed = 0;
    bool measured = false;
    std::string size_error;
    const bool fits = CopyFits(candidate.name, candidate.live, free_bytes, needed, measured, size_error);
    if (!size_error.empty())
    {
      if (first_error.empty()) first_error = size_error;
      NoteSwapFailure(candidate.name);
      auto &warned = size_warned_[candidate.name];
      if (warned != size_error)
        sql_print_warning("DuckDB CDC: table %s is not compacted, the size of its copy cannot be estimated: %s",
                          candidate.name.c_str(), size_error.c_str());
      warned = size_error;
      continue;
    }
    size_warned_.erase(candidate.name);
    if (!fits)
    {
      if (space_warned_.insert(candidate.name).second)
        sql_print_warning("DuckDB CDC: table %s is not compacted, its copy needs %llu bytes of free disk space "
                          "and only %llu are free",
                          candidate.name.c_str(), static_cast<unsigned long long>(needed),
                          static_cast<unsigned long long>(free_bytes));
      if (measured) NoteSwapFailure(candidate.name);
      continue;
    }
    space_warned_.erase(candidate.name);
    name = candidate.name;
    body = candidate.body;
    oid = candidate.oid;
    sql_text = candidate.sql;
    break;
  }
  if (name.empty()) error = first_error;
  return true;
}

void Checkpointer::SwapNextTable(CheckpointResult &result)
{
  ++swap_rounds_;
  std::string table, body, sql_text;
  uint64_t oid = 0;
  if (!PickTable(table, body, oid, sql_text, result.error))
  {
    result.failed = true;
    return;
  }
  if (table.empty())
  {
    if (!result.error.empty()) result.failed = true;
    return;
  }
  result.error.clear();
  auto connection = DuckdbManager::CreateConnection();
  if (!connection)
  {
    result.failed = true;
    result.error = table + ": DuckDB connection unavailable";
    NoteSwapFailure(table);
    return;
  }
  const std::string schema = QuoteName(swap_schema_);
  const std::string source = schema + "." + QuoteName(table);
  const std::string copy = schema + "." + QuoteName(table + "__cdc_compact");
  const std::string statements[] = {
      "BEGIN TRANSACTION",
      "CREATE TABLE " + copy + body,
      "INSERT INTO " + copy + " SELECT * FROM " + source,
      "DROP TABLE " + source,
      "ALTER TABLE " + copy + " RENAME TO " + QuoteName(table),
      "COMMIT"};
  for (const auto &statement : statements)
  {
    auto query = connection->Query(statement);
    if (query->HasError())
    {
      result.failed = true;
      result.error = table + ": " + query->GetError();
      connection->Query("ROLLBACK");
      NoteSwapFailure(table);
      return;
    }
  }
  swap_failures_.erase(table);
}

bool Checkpointer::VacuumDue()
{
  std::lock_guard<std::mutex> guard(mutex_);
  if (online_)
    return phase_ == Phase::WantSnapshot || phase_ == Phase::Ready;
  return vacuum_due_;
}

void Checkpointer::RunVacuum()
{
  if (online_)
  {
    Phase phase;
    bool round;
    {
      std::lock_guard<std::mutex> guard(mutex_);
      phase = phase_;
      round = round_due_;
    }
    if (phase == Phase::WantSnapshot || (phase == Phase::Ready && round))
      PinSnapshot();
    else if (phase == Phase::Ready)
      FinishOnline();
    return;
  }
  CheckpointResult result;
  auto started = std::chrono::steady_clock::now();
  try
  {
    if (!swap_schema_.empty())
      SwapNextTable(result);
    else
    {
      auto connection = DuckdbManager::CreateConnection();
      if (!connection)
        throw std::runtime_error("DuckDB connection unavailable");
      duckdb::unique_ptr<duckdb::QueryResult> query;
      commit_order.run_checkpoint([&] { query = connection->Query("CHECKPOINT"); });
      if (query->HasError())
      {
        result.failed = true;
        result.error = query->GetError();
      }
    }
  }
  catch (const std::exception &error)
  {
    result.failed = true;
    result.error = error.what();
  }
  catch (...)
  {
    result.failed = true;
    result.error = "unknown exception";
  }
  result.microseconds = std::chrono::duration_cast<std::chrono::microseconds>(
      std::chrono::steady_clock::now() - started).count();
  if (vacuum_report_)
    vacuum_report_(result);
  {
    std::lock_guard<std::mutex> guard(mutex_);
    vacuum_due_ = false;
    ++completed_;
  }
  wake_.notify_all();
}

CompactResult CompactAlone(const std::string &schema, const std::string &table, std::string &error)
{
  if (!CompactionUsable())
  {
    error = table + ": compaction disabled, the active transaction check failed its self-test";
    return CompactResult::FAILED;
  }
  auto connection = DuckdbManager::CreateConnection();
  if (!connection)
  {
    error = "DuckDB connection unavailable";
    return CompactResult::FAILED;
  }
  auto run = [&](const std::string &statement) {
    auto query = connection->Query(statement);
    if (!query->HasError()) return true;
    error = table + ": " + query->GetError();
    connection->Query("ROLLBACK");
    return false;
  };
  if (!run("BEGIN TRANSACTION")) return CompactResult::FAILED;
  if (!OldestSnapshot(*connection->context))
  {
    connection->Query("ROLLBACK");
    return CompactResult::SKIPPED;
  }
  auto listed = connection->Query("SELECT sql FROM duckdb_tables() WHERE database_name = current_database() "
                                  "AND schema_name = " + QuoteText(schema) + " AND table_name = " + QuoteText(table));
  auto chunk = listed->HasError() ? nullptr : listed->Fetch();
  if (!chunk || chunk->size() != 1)
  {
    error = table + ": " + (listed->HasError() ? listed->GetError() : std::string("table not found"));
    connection->Query("ROLLBACK");
    return CompactResult::FAILED;
  }
  const std::string sql = chunk->GetValue(0, 0).ToString();
  const std::string prefix = "CREATE TABLE " + duckdb::SQLIdentifier::ToString(schema) + "." +
                             duckdb::SQLIdentifier::ToString(table);
  if (sql.compare(0, prefix.size(), prefix) != 0 || sql.size() <= prefix.size() || sql[prefix.size()] != '(')
  {
    error = table + ": unexpected definition";
    connection->Query("ROLLBACK");
    return CompactResult::FAILED;
  }
  const std::string source = QuoteName(schema) + "." + QuoteName(table);
  const std::string copy = QuoteName(schema) + "." + QuoteName(table + "__cdc_compact");
  const std::string statements[] = {
      "CREATE TABLE " + copy + sql.substr(prefix.size()),
      "INSERT INTO " + copy + " SELECT * FROM " + source,
      "DROP TABLE " + source,
      "ALTER TABLE " + copy + " RENAME TO " + QuoteName(table)};
  for (const auto &statement : statements)
    if (!run(statement)) return CompactResult::FAILED;
  PauseForTest("DUCKDB_CDC_TEST_COMPACT_PAUSE");
  if (OtherTransactions(*connection->context))
  {
    connection->Query("ROLLBACK");
    return CompactResult::SKIPPED;
  }
  WindowTimer window;
  if (!run("COMMIT")) return CompactResult::FAILED;
  return CompactResult::DONE;
}

static constexpr std::chrono::seconds copy_yield_budget{30};
static constexpr uint64_t final_keys = 50000;
static constexpr uint64_t max_rounds = 8;
static const char lost_keys[] = "the table was changed or its changed keys were lost during the copy";

static uint64_t Elapsed(std::chrono::steady_clock::time_point started)
{
  return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - started)
      .count();
}

/*
  The copies that online compactions of this server work on. Whoever looks for
  leftovers holds the lock, so a copy is either in the set or not made yet.
*/
static std::mutex running_copies_mutex;
static std::set<std::string> running_copies;

void Checkpointer::OwnCopy()
{
  std::lock_guard<std::mutex> guard(running_copies_mutex);
  if (running_copies.insert(CopyName()).second)
    owned_copy_ = CopyName();
}

void Checkpointer::DisownCopy()
{
  std::lock_guard<std::mutex> guard(running_copies_mutex);
  running_copies.erase(owned_copy_);
  owned_copy_.clear();
}

/*
  Drops the copies of compactions that a crash or stop of the server ended.
  Without this their tables would not be compacted again.
*/
void Checkpointer::DropLeftoverCopies(duckdb::Connection &connection)
{
  std::lock_guard<std::mutex> guard(running_copies_mutex);
  auto listed = connection.Query(
      "SELECT table_name FROM duckdb_tables() WHERE database_name = current_database() AND schema_name = " +
      QuoteText(swap_schema_) + " AND suffix(table_name, '__cdc_compact') AND comment IN (" +
      QuoteText(copy_marker) + ", 'DT online compaction copy')");
  if (listed->HasError()) return;
  std::vector<std::string> names;
  while (auto chunk = listed->Fetch())
    for (duckdb::idx_t row = 0; row < chunk->size(); ++row)
      names.push_back(QuoteName(swap_schema_) + "." + QuoteName(chunk->GetValue(0, row).ToString()));
  for (const auto &name : names)
  {
    if (running_copies.count(name)) continue;
    auto dropped = connection.Query("DROP TABLE IF EXISTS " + name);
    if (dropped->HasError())
      sql_print_warning("DuckDB: cannot drop %s, the copy of an interrupted compaction: %s", name.c_str(),
                        dropped->GetError().c_str());
    else
      sql_print_information("DuckDB: dropped %s, the copy of an interrupted compaction", name.c_str());
  }
}

std::string Checkpointer::CopyName() const
{
  return QuoteName(swap_schema_) + "." + QuoteName(online_table_ + "__cdc_compact");
}

std::string Checkpointer::KeysName(uint64_t round) const
{
  return "__cdc_compact_keys_" + std::to_string(online_serial_) + "_" + std::to_string(round);
}

void Checkpointer::Announce(Phase phase)
{
  phase_ = phase;
  wake_.notify_all();
  if (!compaction_report_) return;
  CompactionReport report;
  report.phase = static_cast<int>(phase);
  compaction_report_(report);
}

bool Checkpointer::DropCopyNamed(const std::string &table, std::string &error)
{
  try
  {
    if (FailForTest("DUCKDB_CDC_TEST_ONLINE_DROP_FAIL"))
    {
      error = table + ": injected failure of the copy drop";
      return false;
    }
    auto connection = DuckdbManager::CreateConnection();
    if (!connection)
    {
      error = table + ": DuckDB connection unavailable";
      return false;
    }
    auto dropped = connection->Query("DROP TABLE IF EXISTS " + QuoteName(swap_schema_) + "." +
                                     QuoteName(table + "__cdc_compact"));
    if (dropped->HasError())
    {
      error = table + ": " + dropped->GetError();
      return false;
    }
  }
  catch (const std::exception &e)
  {
    error = table + ": " + e.what();
    return false;
  }
  catch (...)
  {
    error = table + ": unknown exception";
    return false;
  }
  return true;
}

void Checkpointer::ReportFailure(const std::string &error)
{
  if (!compaction_report_) return;
  CompactionReport report;
  report.finished = true;
  report.failed = true;
  report.error = error;
  compaction_report_(report);
}

void Checkpointer::DropCopy()
{
  std::string error;
  const bool dropped = DropCopyNamed(online_table_, error);
  {
    std::lock_guard<std::mutex> guard(mutex_);
    if (dropped)
      undropped_.erase(online_table_);
    else
      undropped_.insert(online_table_);
  }
  if (dropped) return;
  sql_print_warning("DuckDB CDC: cannot drop the compaction copy, it is retried: %s", error.c_str());
  ReportFailure(error);
}

bool Checkpointer::RetryDrops()
{
  std::vector<std::string> names;
  {
    std::lock_guard<std::mutex> guard(mutex_);
    names.assign(undropped_.begin(), undropped_.end());
  }
  bool clean = true;
  for (const auto &name : names)
  {
    std::string error;
    if (DropCopyNamed(name, error))
    {
      std::lock_guard<std::mutex> guard(mutex_);
      undropped_.erase(name);
      continue;
    }
    clean = false;
    ReportFailure(error);
  }
  return clean;
}

bool Checkpointer::TableIdentity(duckdb::Connection &connection, uint64_t &oid, std::string &sql,
                                 std::string &error)
{
  auto found = connection.Query(
      "SELECT table_oid, sql FROM duckdb_tables() WHERE database_name = current_database() AND schema_name = " +
      QuoteText(swap_schema_) + " AND table_name = " + QuoteText(online_table_));
  if (found->HasError())
  {
    error = online_table_ + ": " + found->GetError();
    return false;
  }
  auto chunk = found->Fetch();
  if (!chunk || chunk->size() != 1)
  {
    error = online_table_ + ": table is gone";
    return false;
  }
  oid = chunk->GetValue(0, 0).GetValue<int64_t>();
  sql = chunk->GetValue(1, 0).ToString();
  return true;
}

void Checkpointer::Compact()
{
  std::unique_lock<std::mutex> guard(mutex_);
  idle_since_ = completed_;
  while (!stopping_)
  {
    wake_.wait_for(guard, std::chrono::milliseconds(200));
    if (stopping_) break;
    if (completed_ - idle_since_ < online_every_ || phase_ != Phase::None) continue;
    try
    {
      CompactOnce(guard);
    }
    catch (...)
    {
      if (!guard.owns_lock())
        guard.lock();
      Announce(Phase::None);
    }
    if (online_connection_)
      online_connection_.reset();
    idle_since_ = completed_;
  }
}

void Checkpointer::CompactOnce(std::unique_lock<std::mutex> &guard)
{
  CompactionReport report;
  report.finished = true;
  auto fail = [&](const std::string &error) {
    report.failed = true;
    report.error = error;
    if (compaction_report_) compaction_report_(report);
  };
  ++swap_rounds_;
  guard.unlock();
  if (!RetryDrops())
  {
    guard.lock();
    return;
  }
  DisownCopy();
  std::string table, body, sql_text, error;
  uint64_t oid = 0;
  bool picked = false;
  try
  {
    picked = PickTable(table, body, oid, sql_text, error);
  }
  catch (const std::exception &e)
  {
    error = e.what();
  }
  if (!picked || table.empty())
  {
    if (!picked || !error.empty()) fail(error);
    guard.lock();
    return;
  }
  PauseForTest("DUCKDB_CDC_TEST_ONLINE_PICK_PAUSE");
  bool created = false;
  try
  {
    online_table_ = table;
    online_body_ = body;
    online_oid_ = oid;
    online_sql_ = sql_text;
    ++online_serial_;
    OwnCopy();
    auto connection = DuckdbManager::CreateConnection();
    if (!connection)
      throw std::runtime_error(table + ": DuckDB connection unavailable");
    bool made = true;
    for (const std::string &statement : {std::string("BEGIN TRANSACTION"), "CREATE TABLE " + CopyName() + body,
                                         "COMMENT ON TABLE " + CopyName() + " IS " + QuoteText(copy_marker),
                                         std::string("COMMIT")})
    {
      auto query = connection->Query(statement);
      if (query->HasError())
      {
        error = table + ": " + query->GetError();
        made = false;
        connection->Query("ROLLBACK");
        break;
      }
    }
    created = made;
  }
  catch (const std::exception &e)
  {
    error = e.what();
  }
  if (!created)
  {
    NoteSwapFailure(table);
    fail(error);
    guard.lock();
    return;
  }
  guard.lock();
  online_error_.clear();
  online_copy_us_ = 0;
  online_rounds_ = 0;
  round_due_ = false;
  Announce(Phase::WantSnapshot);
  wake_.wait(guard, [this] { return stopping_ || phase_ != Phase::WantSnapshot; });
  if (stopping_) return;
  bool first = true;
  while (true)
  {
    std::string failure = online_error_;
    guard.unlock();
    auto started = std::chrono::steady_clock::now();
    bool done = false;
    if (failure.empty())
    {
      try
      {
        if (first)
          done = CopyTable(failure);
        else
        {
          PauseForTest("DUCKDB_CDC_TEST_ONLINE_CATCHUP_PAUSE");
          done = CatchUp(*online_connection_, pinned_keys_, pinned_filled_, pinned_pk_list_, failure) &&
                 !online_connection_->Query("COMMIT")->HasError();
        }
        if (!done && failure.empty()) failure = online_table_ + ": catch-up round failed";
      }
      catch (const std::exception &e)
      {
        failure = e.what();
      }
    }
    const uint64_t spent = Elapsed(started);
    if (done && !first) CdcStage::RetainRelease(pinned_keys_, pinned_rows_);
    guard.lock();
    online_connection_.reset();
    online_copy_us_ += spent;
    if (stopping_) return;
    if (!done)
    {
      guard.unlock();
      DropCopy();
      CdcStage::RetainEnd();
      NoteSwapFailure(online_table_);
      report.copy_us = online_copy_us_;
      report.rounds = online_rounds_;
      fail(failure);
      guard.lock();
      Announce(Phase::None);
      return;
    }
    first = false;
    std::string keys, pk_list;
    bool filled = false;
    uint64_t rows = 0;
    CdcStage::RetainPeek(keys, filled, pk_list, rows);
    round_due_ = rows > final_keys && online_rounds_ < max_rounds;
    Announce(Phase::Ready);
    wake_.wait(guard, [this] { return stopping_ || phase_ != Phase::Ready; });
    if (stopping_) return;
    if (phase_ == Phase::Swapping)
    {
      wake_.wait(guard, [this] { return stopping_ || phase_ == Phase::None; });
      return;
    }
    if (phase_ != Phase::CatchingUp) return;
  }
}

bool Checkpointer::CopyTable(std::string &error)
{
  auto &connection = *online_connection_;
  const std::string source = QuoteName(swap_schema_) + "." + QuoteName(online_table_);
  auto bounds = connection.Query("SELECT max(rowid), count(*) FROM " + source);
  if (bounds->HasError())
  {
    error = online_table_ + ": " + bounds->GetError();
    return false;
  }
  auto chunk = bounds->Fetch();
  int64_t last = -1;
  uint64_t expected = 0;
  if (chunk && chunk->size() == 1)
  {
    if (!chunk->GetValue(0, 0).IsNull())
      last = chunk->GetValue(0, 0).GetValue<int64_t>();
    expected = chunk->GetValue(1, 0).GetValue<int64_t>();
  }
  auto writer = DuckdbManager::CreateConnection();
  if (!writer)
  {
    error = online_table_ + ": DuckDB connection unavailable";
    return false;
  }
  std::unique_ptr<duckdb::Appender> appender;
  uint64_t in_commit = 0;
  uint64_t commit_bytes = 0;
  uint64_t max_commit_bytes = 0;
  uint64_t commits = 0;
  const uint64_t commit_limit = CopyCommitBytes();
  std::chrono::steady_clock::duration yielded{};
  auto started = std::chrono::steady_clock::now();
  uint64_t copied = 0;
  for (int64_t from = 0; from <= last; from += copy_chunk_rows)
  {
    {
      std::string keys, pk_list;
      bool filled = false;
      uint64_t rows = 0;
      if (!CdcStage::RetainPeek(keys, filled, pk_list, rows))
      {
        error = online_table_ + ": " + lost_keys;
        return false;
      }
    }
    {
      std::unique_lock<std::mutex> guard(mutex_);
      const auto wait_started = std::chrono::steady_clock::now();
      while (!stopping_ && WalReached() &&
             yielded + (std::chrono::steady_clock::now() - wait_started) < copy_yield_budget)
        wake_.wait_for(guard, std::chrono::milliseconds(50));
      yielded += std::chrono::steady_clock::now() - wait_started;
      if (stopping_)
      {
        error = "stopping";
        return false;
      }
    }
    auto submitted = connection.Submit("SELECT * FROM " + source + " WHERE rowid >= " + std::to_string(from) +
                                       " AND rowid < " + std::to_string(from + int64_t(copy_chunk_rows)));
    if (submitted->HasError())
    {
      error = online_table_ + ": " + submitted->GetError();
      return false;
    }
    duckdb::QueryResultStream<> selected(std::move(submitted));
    while (auto rows = selected.Fetch())
    {
      rows->Flatten();
      const uint64_t row_bytes = rows->size() ? rows->GetAllocationSize() / rows->size() + 1 : 0;
      for (duckdb::idx_t offset = 0; offset < rows->size();)
      {
        if (!appender)
          appender = std::make_unique<duckdb::Appender>(*writer, duckdb::Identifier(swap_schema_),
                                                        duckdb::Identifier(online_table_ + "__cdc_compact"));
        const uint64_t byte_room = row_bytes ? std::max<uint64_t>(1, (commit_limit - std::min(commit_limit, commit_bytes)) / row_bytes)
                                             : copy_commit_rows;
        const duckdb::idx_t take = std::min<uint64_t>({uint64_t(rows->size() - offset), copy_commit_rows - in_commit, byte_room});
        if (offset == 0 && take == rows->size())
          appender->AppendDataChunk(*rows);
        else
        {
          duckdb::DataChunk part;
          part.InitializeEmpty(rows->GetTypes());
          part.Slice(*rows, offset, offset + take);
          appender->AppendDataChunk(part);
        }
        offset += take;
        in_commit += take;
        commit_bytes += take * row_bytes;
        copied += take;
        if (in_commit == copy_commit_rows || commit_bytes >= commit_limit)
        {
          appender->Close();
          appender.reset();
          max_commit_bytes = std::max(max_commit_bytes, commit_bytes);
          ++commits;
          in_commit = 0;
          commit_bytes = 0;
        }
      }
    }
    PauseForTest("DUCKDB_CDC_TEST_ONLINE_COPY_PAUSE");
    if (FailForTest("DUCKDB_CDC_TEST_ONLINE_COPY_FAIL"))
    {
      error = online_table_ + ": injected copy failure";
      return false;
    }
    if (copy_rows_per_sec_)
    {
      auto due = started + std::chrono::microseconds(copied * 1000000 / copy_rows_per_sec_);
      std::unique_lock<std::mutex> guard(mutex_);
      wake_.wait_until(guard, due, [this] { return stopping_; });
    }
  }
  if (appender)
  {
    appender->Close();
    appender.reset();
    max_commit_bytes = std::max(max_commit_bytes, commit_bytes);
    ++commits;
  }
#ifdef DUCKDB_CDC_TEST_HOOKS
  sql_print_information("DuckDB CDC test: copy of %s commits=%llu max_commit_bytes=%llu", online_table_.c_str(),
                        static_cast<unsigned long long>(commits), static_cast<unsigned long long>(max_commit_bytes));
#endif
  auto counted = writer->Query("SELECT count(*) FROM " + CopyName());
  auto counted_chunk = counted->HasError() ? nullptr : counted->Fetch();
  if (!counted_chunk || counted_chunk->size() != 1)
  {
    error = online_table_ + ": " + (counted->HasError() ? counted->GetError() : std::string("no copy row count"));
    return false;
  }
  const uint64_t in_copy = counted_chunk->GetValue(0, 0).GetValue<int64_t>();
  if (in_copy != expected || copied != expected)
  {
    error = online_table_ + ": the copy has " + std::to_string(in_copy) + " rows, the snapshot has " +
            std::to_string(expected);
    return false;
  }
  auto committed = connection.Query("COMMIT");
  if (committed->HasError())
  {
    error = online_table_ + ": " + committed->GetError();
    return false;
  }
  return true;
}

bool Checkpointer::CatchUp(duckdb::Connection &connection, const std::string &keys, bool filled,
                           const std::string &pk_list, std::string &error)
{
  if (!filled) return true;
  const std::string source = QuoteName(swap_schema_) + "." + QuoteName(online_table_);
  const std::string changed = "(" + pk_list + ") IN (SELECT " + pk_list + " FROM cdc_stage.main." +
                              QuoteName(keys) + ")";
  for (const auto &statement : {"DELETE FROM " + CopyName() + " WHERE " + changed,
                                "INSERT INTO " + CopyName() + " SELECT * FROM " + source + " WHERE " + changed})
  {
    auto query = connection.Query(statement);
    if (query->HasError())
    {
      error = online_table_ + ": " + query->GetError();
      return false;
    }
  }
  return true;
}

void Checkpointer::PinSnapshot()
{
  std::shared_ptr<duckdb::Connection> connection;
  std::string error;
  try
  {
    connection = DuckdbManager::CreateConnection();
    if (!connection)
      throw std::runtime_error(online_table_ + ": DuckDB connection unavailable");
    const std::string source = QuoteName(swap_schema_) + "." + QuoteName(online_table_);
    for (const std::string statement : {std::string("BEGIN TRANSACTION"), "SELECT 1 FROM " + source + " LIMIT 1"})
    {
      auto query = connection->Query(statement);
      if (query->HasError())
      {
        error = online_table_ + ": " + query->GetError();
        break;
      }
    }
    uint64_t oid = 0;
    std::string sql;
    if (error.empty() && !TableIdentity(*connection, oid, sql, error) && error.empty())
      error = online_table_ + ": table identity unavailable";
    if (error.empty() && (oid != online_oid_ || sql != online_sql_))
      error = online_table_ + ": table changed before the copy";
  }
  catch (const std::exception &e)
  {
    error = e.what();
  }
  catch (...)
  {
    error = "unknown exception";
  }
  std::lock_guard<std::mutex> guard(mutex_);
  if (phase_ == Phase::WantSnapshot)
  {
    CdcStage::RetainBegin(swap_schema_, online_table_, KeysName(0));
    online_connection_ = connection;
    online_error_ = error;
    Announce(Phase::Copying);
  }
  else
  {
    ++online_rounds_;
    if (!CdcStage::RetainRotate(KeysName(online_rounds_), pinned_keys_, pinned_filled_, pinned_pk_list_,
                                pinned_rows_) &&
        error.empty())
      error = online_table_ + ": " + lost_keys;
    online_connection_ = connection;
    online_error_ = error;
    Announce(Phase::CatchingUp);
  }
  wake_.notify_all();
}

void Checkpointer::FinishOnline()
{
  CompactionReport report;
  report.finished = true;
  CheckpointResult result;
  {
    std::lock_guard<std::mutex> guard(mutex_);
    Announce(Phase::Swapping);
  }
  PauseForTest("DUCKDB_CDC_TEST_ONLINE_FINISH_PAUSE");
  auto started = std::chrono::steady_clock::now();
  std::string keys, pk_list, error;
  bool filled = false;
  uint64_t rows = 0;
  try
  {
    bool intact = CdcStage::RetainPeek(keys, filled, pk_list, rows);
    auto connection = DuckdbManager::CreateConnection();
    if (!connection)
      throw std::runtime_error(online_table_ + ": DuckDB connection unavailable");
    uint64_t oid = 0;
    std::string sql;
    if (!intact)
      error = online_table_ + ": " + lost_keys;
    else if (TableIdentity(*connection, oid, sql, error) && (oid != online_oid_ || sql != online_sql_))
      error = online_table_ + ": table changed during the copy";
    if (error.empty())
    {
      const std::string source = QuoteName(swap_schema_) + "." + QuoteName(online_table_);
      bool ok = !connection->Query("BEGIN TRANSACTION")->HasError();
      if (ok) ok = CatchUp(*connection, keys, filled, pk_list, error);
      if (ok) PauseForTest("DUCKDB_CDC_TEST_ONLINE_SWAP_PAUSE");
      if (ok && FailForTest("DUCKDB_CDC_TEST_ONLINE_SWAP_FAIL"))
      {
        ok = false;
        error = online_table_ + ": injected swap failure";
      }
      if (ok)
      {
        auto counted = connection->Query("SELECT (SELECT count(*) FROM " + source + "), (SELECT count(*) FROM " +
                                         CopyName() + ")");
        auto counts = counted->HasError() ? nullptr : counted->Fetch();
        if (!counts || counts->size() != 1)
        {
          ok = false;
          error = online_table_ + ": " + (counted->HasError() ? counted->GetError() : std::string("no row counts"));
        }
        else if (counts->GetValue(0, 0).GetValue<int64_t>() != counts->GetValue(1, 0).GetValue<int64_t>())
        {
          ok = false;
          error = online_table_ + ": the copy has " + std::to_string(counts->GetValue(1, 0).GetValue<int64_t>()) +
                  " rows, the table has " + std::to_string(counts->GetValue(0, 0).GetValue<int64_t>());
        }
      }
      for (const std::string statement : {"DROP TABLE " + source,
                                          "COMMENT ON TABLE " + CopyName() + " IS NULL",
                                          "ALTER TABLE " + CopyName() + " RENAME TO " + QuoteName(online_table_),
                                          std::string("COMMIT")})
      {
        if (!ok) break;
        auto query = connection->Query(statement);
        if (query->HasError())
        {
          ok = false;
          error = online_table_ + ": " + query->GetError();
        }
      }
      if (!ok)
      {
        if (error.empty()) error = online_table_ + ": swap failed";
        connection->Query("ROLLBACK");
      }
    }
  }
  catch (const std::exception &e)
  {
    error = e.what();
  }
  catch (...)
  {
    error = "unknown exception";
  }
  if (!error.empty())
  {
    DropCopy();
    std::lock_guard<std::mutex> guard(mutex_);
    NoteSwapFailure(online_table_);
  }
  CdcStage::RetainEnd();
  result.microseconds = Elapsed(started);
  result.failed = !error.empty();
  result.error = error;
  if (vacuum_report_)
    vacuum_report_(result);
  std::lock_guard<std::mutex> guard(mutex_);
  report.failed = !error.empty();
  report.error = error;
  report.copy_us = online_copy_us_;
  report.swap_us = result.microseconds;
  report.keys = rows;
  report.rounds = online_rounds_;
  if (error.empty()) swap_failures_.erase(online_table_);
  if (compaction_report_) compaction_report_(report);
  Announce(Phase::None);
  wake_.notify_all();
}

}
