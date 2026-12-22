#include "dt_copy_size.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

extern "C" int32_t duckdb_register_static_extensions(void);

using myduck::LiveRowBytes;
using myduck::PersistedTableBytes;

namespace
{
int failures= 0;
std::unique_ptr<duckdb::Connection> connection;
std::string path;

void Check(bool ok, const std::string &what)
{
  if (ok)
    return;
  ++failures;
  std::printf("FAIL %s\n", what.c_str());
}

void Sql(const std::string &statement)
{
  auto result= connection->Query(statement);
  Check(!result->HasError(), statement + ": " + (result->HasError() ? result->GetError() : ""));
}

uint64_t Number(const std::string &query)
{
  auto result= connection->Query(query);
  if (result->HasError())
  {
    Check(false, query + ": " + result->GetError());
    return 0;
  }
  return result->Fetch()->GetValue(0, 0).GetValue<uint64_t>();
}

uint64_t Persisted(const std::string &table)
{
  uint64_t bytes= 0;
  std::string error;
  Check(PersistedTableBytes(*connection, table, bytes, error), table + ": persisted size: " + error);
  return bytes;
}

uint64_t Live(const std::string &table)
{
  uint64_t bytes= 0;
  std::string error;
  Check(LiveRowBytes(*connection, table, Number("SELECT count(*) FROM " + table), bytes, error),
        table + ": live size: " + error);
  return bytes;
}

uint64_t FileBytes(const std::string &file)
{
  struct stat st;
  return stat(file.c_str(), &st) == 0 ? uint64_t(st.st_size) : 0;
}

uint64_t CopySize(const std::string &table, uint64_t &logged)
{
  Sql("CREATE TABLE copied AS FROM " + table + " LIMIT 0");
  Sql("CHECKPOINT");
  Sql("INSERT INTO copied FROM " + table);
  logged= FileBytes(path + ".wal");
  Sql("CHECKPOINT");
  const uint64_t bytes= Persisted("copied");
  Sql("DROP TABLE copied");
  Sql("CHECKPOINT");
  return bytes;
}

struct Sizes
{
  uint64_t stored, live, copy, logged;
};

Sizes Shape(const std::string &name, const std::string &columns, const std::string &rows, const std::string &dead)
{
  Sql("CREATE TABLE main.shape (" + columns + ")");
  Sql("INSERT INTO main.shape " + rows);
  Sql("CHECKPOINT");
  Sql("DELETE FROM main.shape WHERE " + dead);
  Sizes sizes{Persisted("main.shape"), Live("main.shape"), 0, 0};
  sizes.copy= CopySize("main.shape", sizes.logged);
  const bool small= Number("SELECT count(*) FROM main.shape") < DEFAULT_ROW_GROUP_SIZE;
  Check(sizes.logged <= (small ? sizes.live : 0) + 65536,
        name + ": the copy logs its rows only below a row group and at most their live bytes, logged " +
            std::to_string(sizes.logged) + ", live " + std::to_string(sizes.live));
  Check(sizes.copy <= 2 * std::min(sizes.stored, sizes.live),
        name + ": the copy of " + std::to_string(sizes.copy) + " bytes fits twice the estimate, stored " +
            std::to_string(sizes.stored) + ", live " + std::to_string(sizes.live));
  Sql("DROP TABLE main.shape");
  return sizes;
}

const std::string kColumns= "id INTEGER, v VARCHAR";

std::string LargeWhen(const std::string &condition, uint64_t rows)
{
  const std::string from= " FROM range(" + std::to_string(rows) + ") t(i)";
  return "SELECT * FROM (SELECT i, string_agg(md5(concat(i, '-', p)), '') AS v" + from +
         ", range(600) r(p) WHERE " + condition + " GROUP BY i UNION ALL SELECT i, 'x'" + from + " WHERE NOT (" +
         condition + ")) ORDER BY i";
}

void EvenRows()
{
  const auto sizes= Shape("even rows", kColumns + ", n BIGINT",
                          "SELECT i, md5(i::VARCHAR), (hash(i) & 1048575)::BIGINT FROM range(1000000) t(i)", "id % 100 <> 0");
  Check(sizes.live * 8 < sizes.stored, "even rows: a table that is 99 percent dead is charged a small part of its blocks");
}

void FixedRows()
{
  const auto sizes= Shape("fixed width rows", "id INTEGER, a BIGINT, b DOUBLE",
                          "SELECT i, (hash(i) & 1048575)::BIGINT, random() FROM range(1000000) t(i)", "id % 100 <> 0");
  Check(sizes.live < 10000 * 32, "fixed width rows are charged their width");
}

void LargeRowsLeft()
{
  const uint64_t mib= uint64_t(1) << 20;
  auto sizes= Shape("one row group", kColumns, LargeWhen("i < 1000", 100000), "id >= 1000");
  Check(std::min(sizes.stored, sizes.live) > 8 * mib, "one row group: the 1000 large rows left are charged in full");
  sizes= Shape("two row groups", kColumns, LargeWhen("i < 1000", 245760), "id >= 1000");
  Check(std::min(sizes.stored, sizes.live) > 8 * mib, "between row groups: the large rows of the first one are charged in full");
  sizes= Shape("many row groups", kColumns, LargeWhen("i % 1000 = 0", 1000000), "id % 1000 <> 0");
  Check(std::min(sizes.stored, sizes.live) > 8 * mib, "many row groups: the large rows left in every group are charged in full");
}

void CompressibleRowsLeft()
{
  const std::string words= "SELECT i, repeat_row.w FROM range(100000) t(i), (SELECT string_agg(concat('key', p % 7), ',') AS w "
                           "FROM range(400) r(p)) repeat_row";
  auto sizes= Shape("compressible rows below a row group", kColumns, words, "id % 2 = 0");
  Check(sizes.logged > 4 * sizes.stored, "compressible rows below a row group: the log is larger than the stored table");
  sizes= Shape("bulk copy", kColumns, "SELECT i, md5(i::VARCHAR) FROM range(500000) t(i)", "id % 2 = 0");
  Check(sizes.logged < 65536, "bulk copy: rows of a full row group are not logged");
}

void SmallRowsLeft()
{
  const auto sizes= Shape("small rows left", kColumns, LargeWhen("i < 1000", 100000), "id < 1000");
  Check(sizes.live * 3 < sizes.stored, "small rows left: the deleted large rows are not charged");
}

void OnlyInWal()
{
  Sql("CREATE TABLE main.fresh (" + kColumns + ", b BLOB)");
  Sql("INSERT INTO main.fresh SELECT i, repeat('ñ', 100), '\\xAA\\xBB\\xCC'::BLOB FROM range(1000) t(i)");
  Check(Persisted("main.fresh") == 0, "a table that is only in the WAL has no blocks");
  const uint64_t live= Live("main.fresh");
  Check(live >= 1000 * (4 + 200 + 3) && live < 1000 * 300, "WAL only rows are measured in bytes, not characters");
  Sql("DELETE FROM main.fresh");
  Check(Live("main.fresh") == 0, "no live rows take no space");
  Sql("DROP TABLE main.fresh");
}

void NoEstimate()
{
  uint64_t bytes= 0;
  std::string error;
  Check(!PersistedTableBytes(*connection, "main.missing", bytes, error) && !error.empty(),
        "the stored size of a missing table is an error");
  error.clear();
  Check(!LiveRowBytes(*connection, "main.missing", 1, bytes, error) && !error.empty(),
        "the live size of a missing table is an error");
  Sql("CREATE TABLE main.nested (id INTEGER, l INTEGER[])");
  error.clear();
  Check(!LiveRowBytes(*connection, "main.nested", 1, bytes, error) && !error.empty(),
        "a column that cannot be measured has no estimate");
  Sql("DROP TABLE main.nested");
}
}

int main()
{
  if (duckdb_register_static_extensions() != 0)
  {
    std::printf("FAIL cannot register the linked extensions\n");
    return 1;
  }
  const char *base= std::getenv("TMPDIR");
  std::string directory= std::string(base && *base ? base : "/tmp") + "/dt-copy-size-XXXXXX";
  if (!mkdtemp(&directory[0]))
  {
    std::printf("FAIL cannot create a directory\n");
    return 1;
  }
  path= directory + "/test.db";
  {
    duckdb::DuckDB database(path);
    connection= std::make_unique<duckdb::Connection>(database);
    Sql("SET autoload_known_extensions = true");
    EvenRows();
    FixedRows();
    LargeRowsLeft();
    SmallRowsLeft();
    CompressibleRowsLeft();
    OnlyInWal();
    NoEstimate();
    connection.reset();
  }
  unlink(path.c_str());
  unlink((path + ".wal").c_str());
  rmdir(directory.c_str());
  if (failures)
  {
    std::printf("%d checks failed\n", failures);
    return 1;
  }
  std::printf("dt_copy_size_test: all checks passed\n");
  return 0;
}
