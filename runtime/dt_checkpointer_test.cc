// Pins the two decisions the vacuum path makes without a server: how large the copy of a table is
// (Checkpointer::TableBytes feeds EstimateCopy) and whether a table may be compacted at all
// (DecideVacuumCandidate / DecideVacuumAffordable feed Checkpointer::PickTable).
//
// The matrix is the one the review asked for: (persisted, deleted, inserted, live) with the
// relations 10/8/5/7, 10/0/0/10, 10/9/0/1, 0/0/10/10, 10/0/90/100 and 1M/0.9M/0/0.1M, over narrow,
// wide and mixed row widths, including the case where a new row is four times as wide as the
// persisted average. What the numbers mean here was measured on the engine's DuckDB (see the
// commit message): rows appended in whole row groups are written to blocks at commit and are
// counted as persisted, while rows still in a partially filled row group are not -- those are the
// "inserted" rows of the matrix, and sum(count) where persistent is not set measures them.

#include "dt_checkpointer.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace
{

using myduck::CopyBasis;
using myduck::CopyEstimate;
using myduck::CopyFacts;
using myduck::DecideVacuumAffordable;
using myduck::DecideVacuumCandidate;
using myduck::EstimateCopy;
using myduck::VacuumCandidate;
using myduck::VacuumSkip;
using myduck::VacuumSkipName;

int failures = 0;

void Check(bool ok, const std::string &what)
{
  if (ok) return;
  ++failures;
  std::printf("FAIL %s\n", what.c_str());
}

std::string Bytes(double value)
{
  char buffer[64];
  std::snprintf(buffer, sizeof(buffer), "%.0f", value);
  return buffer;
}

// The live-scaled figure: persisted_bytes scaled by the live share, plus the declared width for
// the rows beyond the persisted count. foundry scaled by the stored rows instead.
double OldFigure(double persisted_rows, double persisted_bytes, double live, double width)
{
  const double scaled = persisted_bytes * (live < persisted_rows ? live / persisted_rows : 1.0);
  const double width_per_row = std::max(64.0, width);
  return scaled + (live > persisted_rows ? (live - persisted_rows) * width_per_row : 0.0);
}

struct Point
{
  const char *name;
  double persisted;   // rows whose data is in blocks
  double deleted;     // of those, rows deleted since
  double inserted;    // live rows still in a row group without a block
  double live;        // count(*)
};

// Every point satisfies live = persisted - deleted + inserted.
const Point points[] = {
    {"10/8/5/7", 10e6, 8e6, 5e6, 7e6},      {"10/0/0/10", 10e6, 0, 0, 10e6},
    {"10/9/0/1", 10e6, 9e6, 0, 1e6},        {"0/0/10/10", 0, 0, 10e6, 10e6},
    {"10/0/90/100", 10e6, 0, 90e6, 100e6},  {"1M/0.9M/0/0.1M", 1e6, 0.9e6, 0, 0.1e6},
};

struct Widths
{
  const char *name;
  // Bytes one persisted row occupies in its blocks: persisted_bytes / persisted_rows.
  double density;
  // The width the estimate is given for a row the measured blocks do not cover.
  double charged;
};

const Widths widths[] = {
    {"narrow int", 40, 64},
    {"wide varchar", 1000, 68},
    {"mixed", 150, 200},
    {"new rows 4x the persisted density", 100, 400},
};

CopyFacts Facts(const Point &point, const Widths &width)
{
  CopyFacts facts;
  facts.live_rows = uint64_t(point.live);
  facts.persisted_rows = point.persisted;
  facts.persisted_bytes = uint64_t(point.persisted * width.density);
  // The rows the measured blocks do not cover: exactly the inserted rows when they are the only
  // rows outside the blocks.
  facts.not_persisted_rows = uint64_t(point.inserted);
  facts.width = uint64_t(width.charged);
  return facts;
}

// What the copy holds when every row is charged the width the estimate was given: the live rows the
// blocks keep at their density, and the live rows the blocks do not cover at the declared width.
double Truth(const Point &point, const Widths &width)
{
  if (point.persisted < 1) return point.live * std::max(64.0, width.charged);
  return (point.persisted - point.deleted) * width.density + point.inserted * width.charged;
}

void CheckMatrix()
{
  for (const auto &point : points)
    for (const auto &width : widths)
    {
      const std::string where = std::string(point.name) + " / " + width.name;
      const CopyEstimate estimate = EstimateCopy(Facts(point, width));
      const double truth = Truth(point, width);
      // The basis follows the numbers: rows in memory that the live count fully explains leave
      // nothing to guess, and rows that can be dead as well do.
      const bool explained = point.inserted == std::max(0.0, point.live - point.persisted);
      Check(estimate.basis == (point.persisted < 1
                                   ? CopyBasis::EmptyFile
                                   : (explained ? CopyBasis::MeasuredSplit : CopyBasis::BoundedSplit)),
            where + ": the basis follows the rows the blocks do not cover");
      Check(double(estimate.bytes) + 1.0 >= truth,
            where + ": estimate " + Bytes(double(estimate.bytes)) + " is below the copy " + Bytes(truth));
      if (estimate.basis == CopyBasis::MeasuredSplit || estimate.basis == CopyBasis::EmptyFile)
        Check(double(estimate.bytes) <= truth + 1.0,
              where + ": a measured estimate " + Bytes(double(estimate.bytes)) + " is above the copy " +
                  Bytes(truth));
      // Whatever the basis, every live row is charged at most the larger of the two weights.
      const double ceiling =
          point.live * std::max(point.persisted < 1 ? 0.0 : width.density, std::max(64.0, width.charged));
      Check(double(estimate.bytes) <= ceiling + 1.0,
            where + ": estimate " + Bytes(double(estimate.bytes)) + " is above the live rows at the larger " +
                "weight " + Bytes(ceiling));
      // The three quantities are reported apart and they add up.
      Check(estimate.persisted_live + estimate.new_live == uint64_t(point.live),
            where + ": the reported split does not add up to the live rows");
      if (point.persisted >= 1)
        Check(double(estimate.persisted_live) + double(estimate.dead_rows) == point.persisted,
              where + ": the reported dead rows do not fill the persisted count");
    }
}

// The counterexample from the review: 10M rows in blocks, 8M of them deleted, 5M live rows still in
// a row group without a block, 7M live rows in total, and the rows outside the blocks four times as
// wide as the persisted average. Scaling by 7/10 charges 7M * d while the copy holds
// 2M * d + 5M * 4d = 22M * d, which is how the free-space gate opened on a copy that did not fit.
void CheckWideInsertDefect()
{
  Point point = {"10/8/5/7", 10e6, 8e6, 5e6, 7e6};
  Widths width = {"new rows 4x the persisted density", 100, 400};
  const CopyEstimate estimate = EstimateCopy(Facts(point, width));
  const double truth = Truth(point, width);
  const double old_figure = OldFigure(10e6, 10e6 * width.density, 7e6, width.charged);
  Check(old_figure + 1.0 < truth, "the live-scaled figure was expected to be below the copy of 10/8/5/7");
  Check(double(estimate.bytes) + 1.0 >= truth,
        "the estimate " + Bytes(double(estimate.bytes)) + " does not cover the copy " + Bytes(truth));
  // The live count does not say how many of the rows in memory are live, so the split is open; but
  // the number of rows in memory does bound it, and here the end of that range is the copy itself.
  Check(estimate.basis == CopyBasis::BoundedSplit, "10/8/5/7 leaves the split of the memory rows open");
  Check(estimate.new_live == 5e6, "10/8/5/7 charges the 5M rows the memory can hold, not all 7M live rows");
  Check(estimate.persisted_live == 2e6 && estimate.dead_rows == 8e6,
        "10/8/5/7 reports 2M live rows in the blocks and 8M dead");
}

// A row group without a block can also hold rows that were deleted again: the live rows outside the
// blocks are then unknown between the two bounds, and the estimate takes the worse end.
void CheckBoundedSplit()
{
  // 10M rows in blocks, 8M deleted, 2M live in the blocks; 5M rows in memory of which only 2M live,
  // so live is 4M and the live rows outside the blocks are somewhere in [max(0, 4M-10M), min(4M,5M)].
  CopyFacts facts;
  facts.live_rows = 4e6;
  facts.persisted_rows = 10e6;
  facts.persisted_bytes = uint64_t(10e6 * 100);
  facts.not_persisted_rows = 5e6;
  facts.width = 400;
  const CopyEstimate estimate = EstimateCopy(facts);
  Check(estimate.basis == CopyBasis::BoundedSplit, "rows in memory without a measured split are the bounded case");
  // The wider rows are the expensive end, so every live row outside the blocks is charged 400: the
  // copy cannot be more than that, and it is more than the live-scaled figure.
  Check(estimate.new_live == 4e6,
        "the bounded case takes the end that charges the declared width");
  Check(double(estimate.bytes) + 1.0 >= 4e6 * 400, "the bounded case covers the widest copy");
  Check(estimate.bytes <= uint64_t(4e6 * 400), "the bounded case does not exceed the live rows at the larger weight");
  const double old_figure = OldFigure(10e6, 10e6 * 100, 4e6, 400);
  Check(double(estimate.bytes) + 1.0 >= old_figure, "the bounded case is never below the live-scaled figure");
}

// The width of a VARCHAR is a declaration, not a measurement: 64 bytes stand for whatever the column
// holds. A copy of wide rows is then understated, which is why the gate keeps its factor of two and
// why the basis says how the split was obtained.
void CheckDeclaredWidthIsAGuess()
{
  CopyFacts facts;
  facts.live_rows = 7e6;
  facts.persisted_rows = 10e6;
  facts.persisted_bytes = uint64_t(10e6 * 100);
  facts.not_persisted_rows = 0;
  facts.width = 68;
  const CopyEstimate estimate = EstimateCopy(facts);
  const double actual = 7e6 * 4000;
  Check(double(estimate.bytes) < actual, "the declared width was expected to understate wide rows");
  Check(estimate.basis == CopyBasis::MeasuredSplit, "the understated case still reports a measured split");
}

// "Nothing in a block" is its own case: every live row comes from the log.
void CheckEmptyFile()
{
  CopyFacts facts;
  facts.live_rows = 10e6;
  facts.width = 64;
  facts.not_persisted_rows = 10e6;
  const CopyEstimate estimate = EstimateCopy(facts);
  Check(estimate.basis == CopyBasis::EmptyFile, "a table with nothing in blocks is the empty-file case");
  Check(estimate.bytes == uint64_t(10e6 * 64), "the empty-file estimate is the declared width per live row");
  Check(estimate.new_live == 10e6 && estimate.persisted_live == 0 && estimate.dead_rows == 0,
        "the empty-file split is reported");

  facts.live_rows = 0;
  facts.not_persisted_rows = 0;
  Check(EstimateCopy(facts).bytes == 0, "an empty table has an empty copy");

  CopyFacts persisted;
  persisted.persisted_rows = 10e6;
  persisted.persisted_bytes = uint64_t(10e6 * 100);
  persisted.width = 64;
  const CopyEstimate gone = EstimateCopy(persisted);
  Check(gone.bytes == 0, "a table whose rows are all deleted has an empty copy");
  Check(gone.dead_rows == 10e6 && gone.persisted_live == 0, "a table whose rows are all deleted is all dead");

  CopyFacts narrow;
  narrow.live_rows = 1000;
  narrow.not_persisted_rows = 1000;
  narrow.width = 8;
  Check(EstimateCopy(narrow).bytes == 1000 * 64, "a row is charged at least 64 bytes");
}

// The estimate grows with the table and never jumps around: more live rows cannot ask for less
// space, more rows outside the blocks cannot ask for less space either, and rows replacing persisted
// ones stay between the two per-row weights.
void CheckMonotonicity()
{
  const double persisted = 10e6, density = 100, width = 400;
  const double low = std::min(density, width), high = std::max(density, width);
  // live, with nothing outside the blocks: the split follows the live count.
  double previous = -1;
  for (uint64_t live = 0; live <= 15e6; live += 500000)
  {
    CopyFacts facts;
    facts.live_rows = live;
    facts.persisted_rows = persisted;
    facts.persisted_bytes = uint64_t(persisted * density);
    facts.width = uint64_t(width);
    const double bytes = double(EstimateCopy(facts).bytes);
    Check(bytes >= previous, "the estimate fell while the live count grew, at " + Bytes(double(live)));
    previous = bytes;
  }
  // inserted, with the rows in blocks fixed: the table grows by rows outside the blocks.
  previous = -1;
  for (uint64_t inserted = 0; inserted <= 10e6; inserted += 250000)
  {
    CopyFacts facts;
    facts.live_rows = 2e6 + inserted;
    facts.persisted_rows = persisted;
    facts.persisted_bytes = uint64_t(persisted * density);
    facts.not_persisted_rows = inserted;
    facts.width = uint64_t(width);
    const double bytes = double(EstimateCopy(facts).bytes);
    Check(bytes >= previous, "the estimate fell while the inserted rows grew, at " + Bytes(double(inserted)));
    previous = bytes;
  }
  // rows in memory that are not live, with the live count fixed: the estimate may only grow, and it
  // cannot leave the range between the two per-row weights.
  const double live_rows = 4e6;
  const double ceiling = live_rows * high;
  for (uint64_t in_memory = 0; in_memory <= 8e6; in_memory += 250000)
  {
    CopyFacts facts;
    facts.live_rows = uint64_t(live_rows);
    facts.persisted_rows = persisted;
    facts.persisted_bytes = uint64_t(persisted * density);
    facts.not_persisted_rows = in_memory;
    facts.width = uint64_t(width);
    const double bytes = double(EstimateCopy(facts).bytes);
    Check(bytes <= ceiling + 1.0,
          "the estimate left the range of the two weights at " + Bytes(double(in_memory)));
  }
  // and the estimate is never below the live rows at the smaller weight.
  for (uint64_t in_memory = 0; in_memory <= 8e6; in_memory += 250000)
  {
    CopyFacts facts;
    facts.live_rows = uint64_t(live_rows);
    facts.persisted_rows = persisted;
    facts.persisted_bytes = uint64_t(persisted * density);
    facts.not_persisted_rows = in_memory;
    facts.width = uint64_t(width);
    const double bytes = double(EstimateCopy(facts).bytes);
    Check(bytes + 1.0 >= live_rows * low,
          "the estimate fell below the live rows at the smaller weight at " + Bytes(double(in_memory)));
  }
}

VacuumCandidate Candidate(uint64_t stored, uint64_t live, uint64_t max_rows, uint32_t min_dead)
{
  VacuumCandidate candidate;
  candidate.stored_rows = stored;
  candidate.live_rows = live;
  candidate.max_table_rows = max_rows;
  candidate.min_dead_percent = min_dead;
  return candidate;
}

void CheckCandidates()
{
  // The table the old filter dropped for good: 10M stored rows, 1M live, a 5M limit. The copy holds
  // 1M rows, so it is within the limit and the table is a candidate again.
  const VacuumCandidate heavy = Candidate(10e6, 1e6, 5e6, 10);
  Check(DecideVacuumCandidate(heavy) == VacuumSkip::None, "10M stored / 1M live is a candidate under a 5M limit");
  Check(heavy.stored_rows > heavy.max_table_rows,
        "the stored count of the same table is above the limit, which is what used to hide it");
  // A small table with almost no live rows is a candidate as well.
  Check(DecideVacuumCandidate(Candidate(1e6, 100, 5e6, 10)) == VacuumSkip::None, "1M stored / 100 live is a candidate");
  // No limit at all.
  Check(DecideVacuumCandidate(Candidate(100e6, 1e6, 0, 10)) == VacuumSkip::None, "a zero limit means no limit");
  // The copy itself is above the limit: the table is skipped, and the reason says so.
  Check(DecideVacuumCandidate(Candidate(100e6, 6e6, 5e6, 10)) == VacuumSkip::AboveMaxRows,
        "a copy of 6M rows is above a 5M limit");
  // The dead share is not reached.
  Check(DecideVacuumCandidate(Candidate(1e6, 950000, 5e6, 10)) == VacuumSkip::BelowDeadPercent,
        "a table with 5 percent dead rows is below a 10 percent threshold");
  // A table without dead rows has nothing to reclaim, whatever the threshold.
  Check(DecideVacuumCandidate(Candidate(1e6, 1e6, 5e6, 0)) == VacuumSkip::BelowDeadPercent,
        "a table without dead rows is skipped");
  // A table this code may not copy at all is its own reason.
  VacuumCandidate ineligible = Candidate(10e6, 1e6, 5e6, 10);
  ineligible.eligible = false;
  Check(DecideVacuumCandidate(ineligible) == VacuumSkip::NotACandidate, "an ineligible table is not a candidate");
  // A table with no stored rows has nothing to compact.
  Check(DecideVacuumCandidate(Candidate(0, 0, 5e6, 0)) == VacuumSkip::NotACandidate,
        "an empty stored table is not a candidate");

  // The free-space gate: twice the estimate has to fit, and a missing estimate is not free.
  Check(DecideVacuumAffordable(false, 0, 1ull << 40) == VacuumSkip::SizeError, "a missing size is an error");
  Check(DecideVacuumAffordable(true, 1000, 1999) == VacuumSkip::NoFreeSpace, "1999 free bytes for a 1000 byte copy");
  Check(DecideVacuumAffordable(true, 1000, 2000) == VacuumSkip::None, "2000 free bytes for a 1000 byte copy");
  Check(DecideVacuumAffordable(true, 0, 0) == VacuumSkip::None, "an empty copy needs no free space");
}

// Every skip is named, and the names are the ones the status variables report.
void CheckReasonNames()
{
  const VacuumSkip skips[] = {VacuumSkip::NotACandidate, VacuumSkip::AboveMaxRows, VacuumSkip::BelowDeadPercent,
                              VacuumSkip::SizeError, VacuumSkip::NoFreeSpace};
  const char *expected[] = {"not_a_candidate", "above_max_rows", "below_dead_percent", "size_error",
                            "no_free_space"};
  for (size_t index = 0; index < sizeof(skips) / sizeof(skips[0]); ++index)
  {
    Check(std::string(VacuumSkipName(skips[index])) == expected[index],
          std::string("the reason ") + expected[index] + " is reported by its own name");
    Check(VacuumSkipName(skips[index])[0] != 0, "a reason has a name");
  }
  Check(std::string(VacuumSkipName(VacuumSkip::None)) == "none", "the taken candidate has no reason");
  // A candidate that is not taken is always reported with one of the reasons above: there is no
  // state in which a table disappears from the scan without a counter.
  const VacuumCandidate candidate = Candidate(1e6, 999999, 0, 50);
  const VacuumSkip skip = DecideVacuumCandidate(candidate);
  Check(skip != VacuumSkip::None && VacuumSkipName(skip)[0] != 0, "a skipped candidate carries a reason");
}

}

int main()
{
  CheckMatrix();
  CheckWideInsertDefect();
  CheckBoundedSplit();
  CheckDeclaredWidthIsAGuess();
  CheckEmptyFile();
  CheckMonotonicity();
  CheckCandidates();
  CheckReasonNames();
  if (failures)
  {
    std::printf("%d checks failed\n", failures);
    return 1;
  }
  std::printf("copy estimate and vacuum candidate filter: all checks passed\n");
  return 0;
}
