#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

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

// The three row counts a copy estimate needs, and where each one comes from. They are different
// numbers and mixing them is what made the old estimate both too small and too large depending on
// the widths of the rows:
//
//   persisted_rows      rows whose data already sits in blocks of the database: the sum of the
//                       segment counts of pragma_storage_info where persistent is set. Deleted rows
//                       are still there, and rows that were appended in whole row groups are there
//                       too, checkpoint or not;
//   not_persisted_rows  rows that are committed but still live in row groups that have no block
//                       yet, so nothing measures their size: the same sum where persistent is not
//                       set. After a checkpoint this is zero and it never exceeds a few row groups,
//                       so it bounds the live rows the copy will hold that the measured bytes do
//                       not cover;
//   live_rows           count(*): the rows the copy will write.
//
// The dead rows are then persisted_rows + not_persisted_rows - live_rows, and the copy is
//
//   copy = persisted_live * d + new_live * w,  d = persisted_bytes / persisted_rows,
//
// where new_live is the live rows that are not covered by the measured blocks and w is the declared
// width charged to them. new_live is not measured exactly, but it is bounded on both sides:
// 0 <= new_live <= not_persisted_rows for the rows that are in memory, and every live row the file
// cannot hold has to be one of them, so new_live >= live_rows - persisted_rows. With
// not_persisted_rows = 0 both bounds are the same number and the split is measured.
//
// The copy is affine in new_live, so its worst case over that range is at one of the two ends. The
// lower end is exactly the figure this file computed before: persisted_bytes scaled by
// live / persisted_rows, plus the declared width for the rows beyond the persisted count. The
// estimate is the larger of the two ends, so it is never below that old figure and it covers the
// case the old one missed: rows that are live but were never written to a block, which the old
// figure charged at the on-disk density of other rows.
//
// It is an upper bound on the bytes only as far as the row widths are known: a VARCHAR is charged
// its declared 64 bytes whatever it holds, and the copy is written into fresh row groups, so the
// figure is a documented estimate with the free-space gate's factor of two as its margin rather
// than a guarantee. CopyBasis says which of the three cases produced it.
enum class CopyBasis
{
  // No rows in blocks at all: every live row is estimated from the declared width.
  EmptyFile = 0,
  // not_persisted_rows is zero, so the split of the live rows is measured.
  MeasuredSplit = 1,
  // Rows are still in memory: the figure is the worst case over the split they allow.
  BoundedSplit = 2
};

struct CopyFacts
{
  // Live rows of the table, from count(*).
  uint64_t live_rows = 0;
  // Rows whose data is in blocks, deleted ones included.
  double persisted_rows = 0;
  // Bytes those rows occupy: the persistent blocks of the table times the database block size.
  uint64_t persisted_bytes = 0;
  // Rows committed but still in row groups without a block: they bound the live rows the measured
  // bytes do not cover.
  uint64_t not_persisted_rows = 0;
  // Bytes charged to one row the measured blocks do not cover: the sum of the declared column
  // widths.
  uint64_t width = 0;
};

struct CopyEstimate
{
  // Bytes the copy is expected to occupy. Zero means that the copy holds no rows; the caller floors
  // the demand at one byte so that the free-space check stays meaningful.
  uint64_t bytes = 0;
  // The split the figure comes from. Reported so that the log and the counters can say what the
  // estimate was made of instead of only how large it came out. The split is the end of the range
  // the worst case was taken at.
  uint64_t persisted_live = 0;
  uint64_t dead_rows = 0;
  uint64_t new_live = 0;
  CopyBasis basis = CopyBasis::EmptyFile;
};

// Estimates the bytes the copy of a table will occupy. Pure: the caller measures the facts.
inline CopyEstimate EstimateCopy(const CopyFacts &facts)
{
  const double width = std::max(64.0, double(facts.width));
  const double live = double(facts.live_rows);
  CopyEstimate estimate;
  if (facts.persisted_rows < 1)
  {
    // Nothing is in a block yet, so every live row of the copy is a row nothing has measured. This
    // used to be wal_bytes_, a log-size threshold that says nothing about the table: with a large
    // threshold the free-space requirement became unreachable, with a small one the requirement
    // said nothing about the copy.
    estimate.basis = CopyBasis::EmptyFile;
    estimate.new_live = facts.live_rows;
    estimate.bytes = uint64_t(std::ceil(live * width));
    return estimate;
  }
  const double per_row = double(facts.persisted_bytes) / facts.persisted_rows;
  // The live rows the measured blocks cannot hold, and the live rows that may be sitting in row
  // groups without a block. A table whose counts disagree (the two queries ran around a commit)
  // keeps both bounds on the same side.
  const double new_live_min = live > facts.persisted_rows ? live - facts.persisted_rows : 0.0;
  const double new_live_max = std::max(new_live_min, std::min(live, double(facts.not_persisted_rows)));
  const double at_min = (live - new_live_min) * per_row + new_live_min * width;
  const double at_max = (live - new_live_max) * per_row + new_live_max * width;
  if (new_live_min == new_live_max)
  {
    // The rows outside the measured blocks are known, so this is the decomposition itself.
    estimate.basis = CopyBasis::MeasuredSplit;
    estimate.new_live = uint64_t(new_live_min);
    estimate.bytes = uint64_t(std::ceil(at_min));
  }
  else
  {
    estimate.basis = CopyBasis::BoundedSplit;
    if (at_max >= at_min)
    {
      estimate.new_live = uint64_t(new_live_max);
      estimate.bytes = uint64_t(std::ceil(at_max));
    }
    else
    {
      estimate.new_live = uint64_t(new_live_min);
      estimate.bytes = uint64_t(std::ceil(at_min));
    }
  }
  estimate.persisted_live = facts.live_rows - estimate.new_live;
  estimate.dead_rows = uint64_t(facts.persisted_rows) - estimate.persisted_live;
  return estimate;
}

// Why a table did not become the next compaction candidate. The names are what the counters and the
// log report, so they are part of the observable behaviour: a table that is skipped is skipped for
// one of these reasons and never in silence.
enum class VacuumSkip
{
  None = 0,
  // Not a table this code may copy: a copy of it exists, its name is the copy suffix, the last
  // attempt failed and the backoff has not passed, its definition is not the one a copy is built
  // from, or it holds no stored rows.
  NotACandidate = 1,
  // The copy would hold more rows than duckdb_cdc_vacuum_max_table_rows allows.
  AboveMaxRows = 2,
  // Too few dead rows to be worth the copy.
  BelowDeadPercent = 3,
  // The copy could not be estimated: the row count, the block size or the column widths did not
  // read, and a missing measurement must not become a cheap estimate.
  SizeError = 4,
  // Free disk space is under twice the estimate.
  NoFreeSpace = 5
};

inline const char *VacuumSkipName(VacuumSkip skip)
{
  switch (skip)
  {
  case VacuumSkip::NotACandidate:
    return "not_a_candidate";
  case VacuumSkip::AboveMaxRows:
    return "above_max_rows";
  case VacuumSkip::BelowDeadPercent:
    return "below_dead_percent";
  case VacuumSkip::SizeError:
    return "size_error";
  case VacuumSkip::NoFreeSpace:
    return "no_free_space";
  case VacuumSkip::None:
    break;
  }
  return "none";
}

// The numbers vacuum_max_table_rows guards. It was written when the limit was compared with the
// stored row count, which includes the dead history: a table that churns a lot reached the limit
// and then never entered compaction again, although the copy of it holds nothing but its live rows
// and the table is exactly the one compaction exists for. The limit is compared with live_rows now,
// so it still bounds the work and the space the copy takes, and it no longer locks out a table
// whose dead share grows.
struct VacuumCandidate
{
  // Every structural check passed: the table may be copied at all.
  bool eligible = true;
  // Rows physically present, dead ones included: duckdb_tables().estimated_size.
  uint64_t stored_rows = 0;
  // Rows count(*) returns.
  uint64_t live_rows = 0;
  // duckdb_cdc_vacuum_max_table_rows: the copy may hold at most this many rows (0 means no limit).
  uint64_t max_table_rows = 0;
  // duckdb_cdc_vacuum_min_dead_percent.
  uint32_t min_dead_percent = 0;
};

// The checks that need nothing but the catalog listing and count(*), in the order they are applied.
inline VacuumSkip DecideVacuumCandidate(const VacuumCandidate &candidate)
{
  if (!candidate.eligible || !candidate.stored_rows)
    return VacuumSkip::NotACandidate;
  if (candidate.max_table_rows && candidate.live_rows > candidate.max_table_rows)
    return VacuumSkip::AboveMaxRows;
  // A table without dead rows has nothing to reclaim, whatever the threshold says.
  if (candidate.live_rows >= candidate.stored_rows)
    return VacuumSkip::BelowDeadPercent;
  const double dead_percent =
      100.0 * double(candidate.stored_rows - candidate.live_rows) / double(candidate.stored_rows);
  if (dead_percent < double(candidate.min_dead_percent))
    return VacuumSkip::BelowDeadPercent;
  return VacuumSkip::None;
}

// The check after the copy has been estimated: twice the estimate has to fit in the free space. The
// factor of two is the margin of the estimate (see EstimateCopy) and the room other writers need.
inline VacuumSkip DecideVacuumAffordable(bool size_known, uint64_t copy_bytes, uint64_t free_bytes)
{
  if (!size_known)
    return VacuumSkip::SizeError;
  if (double(free_bytes) < 2.0 * double(copy_bytes))
    return VacuumSkip::NoFreeSpace;
  return VacuumSkip::None;
}

struct VacuumReasons
{
  uint64_t above_max_rows = 0;
  uint64_t below_dead_percent = 0;
  uint64_t no_free_space = 0;
  uint64_t size_error = 0;
  uint64_t not_a_candidate = 0;
};

// What the vacuum side saw, for SHOW STATUS. The counters cover the tables that were examined; a
// candidate the scan accepted ends it, so the candidates behind it in the same round are not
// counted.
struct VacuumStats
{
  // Rounds that looked for a table to compact (one per PickTable() call).
  uint64_t rounds = 0;
  uint64_t picked = 0;
  // Tables skipped, by reason.
  VacuumReasons skipped;
  // Which of the three estimate cases produced the figures, so that a deployment can tell whether
  // the numbers come from a measured split or from the range rows in memory allow.
  uint64_t estimates_empty_file = 0;
  uint64_t estimates_measured_split = 0;
  uint64_t estimates_bounded_split = 0;
  // The reason each table of the last round was not taken, by table name; a table that was taken is
  // absent. Cleared at the start of each round.
  std::map<std::string, std::string> last_reason;
};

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

  // The counters of the vacuum side, for the status variables.
  VacuumStats ObserveVacuum();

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
  std::map<std::string, std::pair<uint32_t, uint64_t>> swap_failures_;
  VacuumStats vacuum_stats_;
  void CountSkip(VacuumSkip skip, const std::string &table);
  void CountEstimate(CopyBasis basis);
  void SwapNextTable(CheckpointResult &result);
  bool PickTable(std::string &name, std::string &body, uint64_t &oid, std::string &sql_text,
                 std::string &error);
  uint64_t FreeBytes();
  void NoteSwapFailure(const std::string &table);
  // Estimates the size of the copy for `live` rows: the rows the copy writes, not the stored count
  // that includes the dead history. Returns false and fills `error` when the measurements the
  // estimate rests on cannot be read.
  bool TableBytes(const std::string &table, uint64_t live, uint64_t &bytes, std::string &error);
  // Sum of the declared column widths of a table, used to estimate the size of a copy when it has
  // no persisted blocks to measure. Returns false and fills `error` when the catalog cannot be
  // read, because a missing width must not become a one-byte estimate.
  bool DeclaredRowWidth(const std::string &table, uint64_t &width, std::string &error);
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
  std::string KeysName(uint64_t round) const;
};

}
