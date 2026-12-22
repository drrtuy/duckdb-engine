#include "dt_checkpointer.h"

#include <cstdint>
#include <cstdio>
#include <string>

namespace
{

using myduck::VacuumCopySpace;
using myduck::VacuumWalBytes;
using myduck::VacuumCountable;
using myduck::VacuumDeadEnough;
using myduck::VacuumOnlineCopyLogBytes;

int failures = 0;

void Check(bool ok, const std::string &what)
{
  if (ok) return;
  ++failures;
  std::printf("FAIL %s\n", what.c_str());
}

void CheckWalBytes()
{
  uint64_t bytes = 7;
  std::string error;
  Check(VacuumWalBytes("/nonexistent-dir/none.wal", bytes, error) && bytes == 0 && error.empty(),
        "a missing WAL file is an empty WAL");
  bytes = 7;
  Check(!VacuumWalBytes("/dev/null/none.wal", bytes, error) && !error.empty(),
        "a WAL size that cannot be read is an error, not an empty WAL");
  Check(VacuumWalBytes("/dev/null", bytes, error) && bytes == 0, "an existing empty file has no bytes");
}

void CheckCountable()
{
  Check(!VacuumCountable(0, 5000000), "a table without stored rows is not counted");
  Check(VacuumCountable(5000000, 5000000), "5M stored rows are within a 5M limit");
  Check(!VacuumCountable(5000001, 5000000), "5M+1 stored rows are above a 5M limit and not counted");
  Check(VacuumCountable(100000000, 0), "a zero limit means no limit");
}

void CheckDeadEnough()
{
  Check(VacuumDeadEnough(1000000, 900000, 10), "10 percent dead rows meet a 10 percent threshold");
  Check(!VacuumDeadEnough(1000000, 900001, 10), "just under 10 percent dead rows miss a 10 percent threshold");
  Check(VacuumDeadEnough(50, 21, 58), "29 dead of 50 rows are exactly 58 percent and meet a 58 percent threshold");
  Check(!VacuumDeadEnough(50, 22, 57), "28 dead of 50 rows are 56 percent and miss a 57 percent threshold");
  Check(!VacuumDeadEnough(1000000, 950000, 10), "5 percent dead rows miss a 10 percent threshold");
  Check(!VacuumDeadEnough(1000000, 1000000, 0), "a table without dead rows is skipped even at a zero threshold");
  Check(!VacuumDeadEnough(1000000, 1000001, 0), "more live than stored rows is no dead row");
  Check(VacuumDeadEnough(1000000, 999999, 0), "one dead row meets a zero threshold");
  Check(VacuumDeadEnough(1000000, 0, 100), "a table whose rows are all deleted meets a 100 percent threshold");
}

void CheckCopySpace()
{
  Check(VacuumCopySpace(1000, 0) == 2000, "a copy written to blocks only needs twice its bytes");
  Check(VacuumCopySpace(1000, 5000) == 7000, "a copy that goes through the WAL also needs its uncompressed bytes");
  Check(VacuumCopySpace(0, 0) == 0, "an empty copy needs no space");
  Check(VacuumCopySpace(UINT64_MAX / 2 + 1, 0) == UINT64_MAX && VacuumCopySpace(1, UINT64_MAX) == UINT64_MAX,
        "a size that does not fit 64 bits is not wrapped");
}

void CheckOnlineCopyWal()
{
  constexpr uint64_t rows = 122880;
  constexpr uint64_t limit = uint64_t(128) << 20;
  Check(VacuumOnlineCopyLogBytes(rows + rows / 2, (rows + rows / 2) * 512, rows, limit) == (rows + rows / 2) * 512,
        "a partial final commit is charged at most the live bytes");
  Check(VacuumOnlineCopyLogBytes(rows * 100 + 1, (rows * 100 + 1) * 512, rows, limit) == limit,
        "a partial final commit of a large table is charged one commit, not the whole table");
  Check(VacuumOnlineCopyLogBytes(rows * 2, rows * 2 * 512, rows, limit) == 0,
        "complete commits below the byte limit are not charged");
  Check(VacuumOnlineCopyLogBytes(rows * 2, rows * 2 * 4096, rows, limit) == rows * 2 * 4096,
        "wide rows end every commit early and are charged in full");
}

}

int main()
{
  CheckWalBytes();
  CheckCountable();
  CheckDeadEnough();
  CheckCopySpace();
  CheckOnlineCopyWal();
  if (failures)
  {
    std::printf("%d checks failed\n", failures);
    return 1;
  }
  std::printf("vacuum free space and table filter: all checks passed\n");
  return 0;
}
