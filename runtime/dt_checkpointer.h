#pragma once

#include <sys/stat.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>

namespace duckdb
{
class Connection;
}

namespace myduck
{

struct CheckpointResult
{
  uint64_t microseconds = 0;
  bool failed = false;
  std::string error;
};

enum class CompactResult
{
  DONE,
  FAILED,
  SKIPPED
};

CompactResult CompactAlone(const std::string &schema, const std::string &table, std::string &error);

struct CompactionReport
{
  int phase = 0;
  bool finished = false;
  bool failed = false;
  uint64_t copy_us = 0;
  uint64_t swap_us = 0;
  uint64_t keys = 0;
  uint64_t rounds = 0;
  std::string error;
};

struct OnlineCompaction
{
  uint64_t copy_rows_per_sec = 0;
  std::function<void(const CompactionReport &)> report;
};

inline bool VacuumWalBytes(const std::string &path, uint64_t &bytes, std::string &error)
{
  struct stat st;
  bytes = 0;
  if (stat(path.c_str(), &st) == 0)
  {
    bytes = uint64_t(st.st_size);
    return true;
  }
  if (errno == ENOENT)
    return true;
  error = "cannot read the size of " + path + ": " + std::strerror(errno);
  return false;
}

inline bool VacuumCountable(uint64_t stored_rows, uint64_t max_table_rows)
{
  return stored_rows && (!max_table_rows || stored_rows <= max_table_rows);
}

inline bool VacuumDeadEnough(uint64_t stored_rows, uint64_t live_rows, uint32_t min_dead_percent)
{
  return live_rows < stored_rows && (stored_rows - live_rows) * 100 >= uint64_t(min_dead_percent) * stored_rows;
}

inline uint64_t VacuumCopySpace(uint64_t block_bytes, uint64_t logged_bytes)
{
  if (block_bytes > (UINT64_MAX - logged_bytes) / 2) return UINT64_MAX;
  return 2 * block_bytes + logged_bytes;
}

inline uint64_t VacuumOnlineCopyLogBytes(uint64_t live_rows, uint64_t live_bytes, uint64_t commit_rows,
                                         uint64_t commit_bytes)
{
  if (live_bytes / live_rows >= commit_bytes / commit_rows) return live_bytes;
  return live_rows % commit_rows ? std::min(live_bytes, commit_bytes) : 0;
}

class Checkpointer
{
public:
  Checkpointer(std::string wal_path, uint64_t wal_bytes,
               std::function<void(const CheckpointResult &)> report,
               uint32_t vacuum_every = 0,
               std::function<void(const CheckpointResult &)> vacuum_report = nullptr,
               std::string swap_schema = std::string(), uint32_t min_dead_percent = 0,
               uint64_t max_table_rows = 0, const OnlineCompaction *online = nullptr,
               uint64_t max_interval_ms = 0);
  ~Checkpointer();
  Checkpointer(const Checkpointer &) = delete;
  Checkpointer &operator=(const Checkpointer &) = delete;

  bool VacuumDue();
  void RunVacuum();

private:
  void Loop();
  CheckpointResult CheckpointOnce();
  bool WalReached() const;
  bool CheckpointDue() const;

  std::string wal_path_;
  uint64_t wal_bytes_;
  uint64_t max_interval_ms_ = 0;
  std::chrono::steady_clock::time_point last_checkpoint_ = std::chrono::steady_clock::now();
  std::function<void(const CheckpointResult &)> report_;
  std::mutex mutex_;
  std::condition_variable wake_;
  bool stopping_ = false;
  uint32_t vacuum_every_ = 0;
  std::function<void(const CheckpointResult &)> vacuum_report_;
  uint64_t completed_ = 0;
  bool vacuum_due_ = false;
  std::string swap_schema_;
  uint32_t min_dead_percent_ = 0;
  uint64_t max_table_rows_ = 0;
  uint64_t swap_rounds_ = 0;
  bool free_warned_ = false;
  std::set<std::string> space_warned_;
  std::set<std::string> row_id_warned_;
  std::map<std::string, std::string> size_warned_;
  std::map<std::string, std::pair<uint32_t, uint64_t>> swap_failures_;
  void SwapNextTable(CheckpointResult &result);
  bool PickTable(std::string &name, std::string &body, uint64_t &oid, std::string &sql_text,
                 std::string &error);
  uint64_t FreeBytes();
  void NoteSwapFailure(const std::string &table);
  bool CopyFits(const std::string &table, uint64_t live, uint64_t free_bytes, uint64_t &needed, bool &measured,
                std::string &error);
  std::thread thread_;

  enum class Phase { None = 0, WantSnapshot = 1, Copying = 2, Ready = 3, Swapping = 4, CatchingUp = 5 };
  bool online_ = false;
  uint32_t online_every_ = 0;
  uint64_t copy_rows_per_sec_ = 0;
  std::function<void(const CompactionReport &)> compaction_report_;
  Phase phase_ = Phase::None;
  bool round_due_ = false;
  uint64_t idle_since_ = 0;
  std::string online_table_;
  std::string online_body_;
  std::string online_sql_;
  uint64_t online_oid_ = 0;
  std::string online_error_;
  uint64_t online_copy_us_ = 0;
  uint64_t online_rounds_ = 0;
  uint64_t online_serial_ = 0;
  std::string pinned_keys_;
  uint64_t pinned_rows_ = 0;
  std::set<std::string> undropped_;
  std::string owned_copy_;
  std::string pinned_pk_list_;
  bool pinned_filled_ = false;
  std::shared_ptr<duckdb::Connection> online_connection_;
  std::thread compactor_;
  void Compact();
  void CompactOnce(std::unique_lock<std::mutex> &guard);
  bool TableIdentity(duckdb::Connection &connection, uint64_t &oid, std::string &sql,
                     std::string &error);
  bool CopyTable(std::string &error);
  bool CatchUp(duckdb::Connection &connection, const std::string &keys, bool filled,
               const std::string &pk_list, std::string &error);
  void PinSnapshot();
  void FinishOnline();
  void DropCopy();
  bool DropCopyNamed(const std::string &table, std::string &error);
  bool RetryDrops();
  void ReportFailure(const std::string &error);
  void Announce(Phase phase);
  std::string CopyName() const;
  void OwnCopy();
  void DisownCopy();
  void DropLeftoverCopies(duckdb::Connection &connection);
  std::string KeysName(uint64_t round) const;
};

}
