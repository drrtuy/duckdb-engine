#include <my_global.h>

#include "dt_native_stage.h"
#include "duckdb_context.h"
#include "duckdb_manager.h"
#include "dt_stage.h"
#include "dt_stage_rows.h"
#include "dt_stage_catalog.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

std::string quote_duckdb_identifier(const char *name, size_t length)
{
  std::string quoted= "\"";
  for (size_t i= 0; i < length; ++i)
  {
    if (name[i] == '"')
      quoted+= '"';
    quoted+= name[i];
  }
  return quoted + "\"";
}

namespace
{
std::unique_ptr<duckdb::DuckDB> database;
std::vector<std::pair<std::string, std::shared_ptr<myduck::StageRows>>> registered;
}

namespace myduck
{
std::shared_ptr<duckdb::Connection> DuckdbManager::CreateConnection()
{
  return std::make_shared<duckdb::Connection>(*database);
}

void CdcStage::RegisterRows(uint64_t, const std::string &, const std::string &table, const std::string &,
                            const std::string &, std::shared_ptr<StageRows> rows)
{
  registered.emplace_back(table, std::move(rows));
}
}

namespace
{
int failures= 0;

void Check(bool ok, const std::string &what)
{
  if (ok)
    return;
  ++failures;
  std::printf("FAIL %s\n", what.c_str());
}

using Bytes= std::vector<uint8_t>;

void Put(Bytes &out, uint64_t value, unsigned width)
{
  for (unsigned i= 0; i < width; ++i)
    out.push_back(uint8_t(value >> (8 * i)));
}

Bytes Event(uint8_t type, const Bytes &body)
{
  Bytes out;
  Put(out, 0, 4);
  out.push_back(type);
  Put(out, 1, 4);
  Put(out, 19 + body.size(), 4);
  Put(out, 0, 4);
  Put(out, 0, 2);
  out.insert(out.end(), body.begin(), body.end());
  return out;
}

struct Column
{
  bool text;
  bool primary;
};

struct Table
{
  uint64_t id;
  std::string name;
  std::vector<Column> columns;
};

Bytes TableMap(const Table &table)
{
  Bytes body;
  Put(body, table.id, 6);
  Put(body, 0, 2);
  body.push_back(4);
  body.insert(body.end(), {'t', 'e', 's', 't', 0});
  body.push_back(uint8_t(table.name.size()));
  body.insert(body.end(), table.name.begin(), table.name.end());
  body.push_back(0);
  body.push_back(uint8_t(table.columns.size()));
  Bytes metadata;
  for (const auto &column : table.columns)
  {
    body.push_back(column.text ? 15 : 3);
    if (column.text)
      Put(metadata, 200, 2);
  }
  body.push_back(uint8_t(metadata.size()));
  body.insert(body.end(), metadata.begin(), metadata.end());
  Put(body, 0, (table.columns.size() + 7) / 8);
  return Event(19, body);
}

struct Cell
{
  bool null;
  int32_t number;
  std::string text;
};

Cell Int(int32_t value) { return {false, value, {}}; }
Cell Text(const std::string &value) { return {false, 0, value}; }
Cell Null() { return {true, 0, {}}; }

using Image= std::vector<Cell>;

void PutImage(Bytes &body, const Table &table, const Image &image)
{
  uint8_t nulls= 0;
  for (size_t c= 0; c < image.size(); ++c)
    if (image[c].null)
      nulls|= uint8_t(1 << c);
  body.push_back(nulls);
  for (size_t c= 0; c < image.size(); ++c)
  {
    if (image[c].null)
      continue;
    if (table.columns[c].text)
    {
      body.push_back(uint8_t(image[c].text.size()));
      body.insert(body.end(), image[c].text.begin(), image[c].text.end());
    }
    else
      Put(body, uint32_t(image[c].number), 4);
  }
}

Bytes Rows(const Table &table, uint8_t type, const std::vector<Image> &images)
{
  Bytes body;
  Put(body, table.id, 6);
  Put(body, 0, 2);
  body.push_back(uint8_t(table.columns.size()));
  body.push_back(0xff);
  if (type == 24)
    body.push_back(0xff);
  for (const auto &image : images)
    PutImage(body, table, image);
  return Event(type, body);
}

Bytes Write(const Table &table, const std::vector<Image> &images) { return Rows(table, 23, images); }
Bytes Update(const Table &table, const std::vector<Image> &pairs) { return Rows(table, 24, pairs); }
Bytes Delete(const Table &table, const std::vector<Image> &images) { return Rows(table, 25, images); }

struct Batch
{
  std::vector<std::string> statements;

  void Add(const Table &table, const std::vector<Bytes> &events)
  {
    Bytes statement= TableMap(table);
    for (const auto &event : events)
      statement.insert(statement.end(), event.begin(), event.end());
    statements.emplace_back(statement.begin(), statement.end());
  }
};

uint64_t generation= 0;

void Run(myduck::NativeBatch &native, const Batch &batch)
{
  std::vector<const char *> pointers;
  std::vector<size_t> lengths;
  for (const auto &statement : batch.statements)
  {
    pointers.push_back(statement.data());
    lengths.push_back(statement.size());
  }
  duckdb_cdc_effect effect{pointers.data(), lengths.data(), pointers.size()};
  std::vector<unsigned char> flags(pointers.size());
  std::string reason;
  registered.clear();
  const bool all= native.Prepare(&effect, 1, false, flags.data(), flags.size(), reason);
  Check(all, "prepare accepts the batch: " + reason);
  native.Inject(&effect, 0, 1, flags.data(), 0, 0, ++generation);
}

const myduck::StageRows *Staged(const std::string &table)
{
  for (const auto &entry : registered)
    if (entry.first == table)
      return entry.second.get();
  return nullptr;
}

struct Row
{
  duckdb::Value key, value;
  bool marker;
  int64_t row_no;
};

std::vector<Row> Read(const myduck::StageRows &stage)
{
  std::vector<Row> rows;
  for (const auto &chunk : stage.chunks)
    for (duckdb::idx_t r= 0; r < chunk->size(); ++r)
      rows.push_back({chunk->GetValue(0, r), chunk->GetValue(1, r), chunk->GetValue(2, r).GetValue<bool>(),
                      chunk->GetValue(3, r).GetValue<int64_t>()});
  return rows;
}

uint64_t Folds() { return myduck::dt_stage_counters.stage_rows_folded.load(); }
uint64_t Allocs() { return myduck::dt_stage_counters.stage_chunk_allocs.load(); }

const Table numbers{101, "numbers", {{false, true}, {true, false}}};
const Table words{102, "words", {{true, true}, {false, false}}};

void SameKeyFolds(myduck::NativeBatch &native)
{
  const uint64_t folds= Folds();
  Batch batch;
  batch.Add(numbers, {Write(numbers, {{Int(1), Text("a")}, {Int(1), Text("b")}})});
  Run(native, batch);
  const auto *stage= Staged("numbers");
  Check(stage != nullptr, "A,A: stage registered");
  if (!stage)
    return;
  const auto rows= Read(*stage);
  Check(rows.size() == 1 && stage->keys.size() == 1, "A,A: one staged row and one key");
  Check(rows.size() == 1 && rows[0].value == duckdb::Value("b") && !rows[0].marker && rows[0].row_no == 2,
        "A,A: the row holds the second image and its row number");
  Check(Folds() - folds == 1, "A,A: one folded row counted");
}

void NonAdjacentStays(myduck::NativeBatch &native)
{
  const uint64_t folds= Folds();
  Batch batch;
  batch.Add(numbers, {Write(numbers, {{Int(1), Text("a")}, {Int(2), Text("b")}, {Int(1), Text("c")}})});
  Run(native, batch);
  const auto *stage= Staged("numbers");
  const auto rows= stage ? Read(*stage) : std::vector<Row>();
  Check(rows.size() == 3 && stage->keys.size() == 3, "A,B,A: three staged rows");
  Check(rows.size() == 3 && rows[0].value == duckdb::Value("a") && rows[2].value == duckdb::Value("c"),
        "A,B,A: both images of A are kept for the winner selection");
  Check(Folds() == folds, "A,B,A: nothing folded");
}

void InsertThenDelete(myduck::NativeBatch &native)
{
  Batch batch;
  batch.Add(numbers, {Write(numbers, {{Int(5), Text("x")}}), Delete(numbers, {{Int(5), Text("x")}})});
  Run(native, batch);
  const auto *stage= Staged("numbers");
  const auto rows= stage ? Read(*stage) : std::vector<Row>();
  Check(rows.size() == 1, "insert, delete: one staged row");
  Check(rows.size() == 1 && rows[0].marker && rows[0].value.IsNull() && rows[0].key == duckdb::Value::INTEGER(5) &&
            rows[0].row_no == 2,
        "insert, delete: the row is the delete marker with a NULL value");
}

void DeleteThenInsert(myduck::NativeBatch &native)
{
  Batch batch;
  batch.Add(numbers, {Delete(numbers, {{Int(6), Text("p")}}), Write(numbers, {{Int(6), Text("q")}})});
  Run(native, batch);
  const auto *stage= Staged("numbers");
  const auto rows= stage ? Read(*stage) : std::vector<Row>();
  Check(rows.size() == 1 && !rows[0].marker && rows[0].value == duckdb::Value("q"),
        "delete, insert: the row is the inserted image");
}

void UpdateInPlace(myduck::NativeBatch &native)
{
  Batch batch;
  batch.Add(numbers, {Write(numbers, {{Int(7), Text("a")}}),
                      Update(numbers, {{Int(7), Text("a")}, {Int(7), Text("b")}})});
  Run(native, batch);
  const auto *stage= Staged("numbers");
  const auto rows= stage ? Read(*stage) : std::vector<Row>();
  Check(rows.size() == 1 && rows[0].value == duckdb::Value("b"), "insert, update: the row holds the update");
}

void UpdateMovesKey(myduck::NativeBatch &native)
{
  Batch batch;
  batch.Add(numbers, {Write(numbers, {{Int(8), Text("a")}}),
                      Update(numbers, {{Int(8), Text("a")}, {Int(9), Text("a")}})});
  Run(native, batch);
  const auto *stage= Staged("numbers");
  const auto rows= stage ? Read(*stage) : std::vector<Row>();
  Check(rows.size() == 2, "insert, key move: two staged rows");
  Check(rows.size() == 2 && rows[0].key == duckdb::Value::INTEGER(8) && rows[0].marker &&
            rows[1].key == duckdb::Value::INTEGER(9) && !rows[1].marker,
        "insert, key move: the old key becomes a delete marker and the new key follows");
}

void NullsAreOverwritten(myduck::NativeBatch &native)
{
  Batch batch;
  batch.Add(numbers, {Write(numbers, {{Int(10), Null()}, {Int(10), Text("v")}, {Int(11), Text("w")},
                                      {Int(11), Null()}})});
  Run(native, batch);
  const auto *stage= Staged("numbers");
  const auto rows= stage ? Read(*stage) : std::vector<Row>();
  Check(rows.size() == 2, "NULL images: two staged rows");
  Check(rows.size() == 2 && rows[0].value == duckdb::Value("v") && rows[1].value.IsNull(),
        "NULL images: a later value clears the NULL and a later NULL replaces the value");
}

void FoldIntoFlushedChunk(myduck::NativeBatch &native)
{
  const uint64_t allocs= Allocs();
  const int32_t first= std::min<int32_t>(128, STANDARD_VECTOR_SIZE);
  std::vector<Image> images;
  for (int32_t i= 0; i < first; ++i)
    images.push_back({Int(1000 + i), Text("v")});
  images.push_back({Int(1000 + first - 1), Text("last")});
  Batch batch;
  batch.Add(numbers, {Write(numbers, images)});
  Run(native, batch);
  const auto *stage= Staged("numbers");
  const auto rows= stage ? Read(*stage) : std::vector<Row>();
  Check(stage && stage->chunks.size() == 1 && rows.size() == size_t(first), "chunk boundary: the fold opens no chunk");
  Check(rows.size() == size_t(first) && rows[first - 1].value == duckdb::Value("last") &&
            rows[first - 1].row_no == int64_t(first) + 1,
        "chunk boundary: the fold rewrites the last row of the flushed chunk");
  Check(Allocs() - allocs == 1, "chunk boundary: one chunk allocated");
}

void TextKeys(myduck::NativeBatch &native)
{
  const std::string long_key= "a key longer than the inline buffer";
  Batch batch;
  batch.Add(words, {Write(words, {{Text("abc"), Int(1)}, {Text("abc"), Int(2)}, {Text(long_key), Int(3)},
                                  {Text(long_key), Int(4)}, {Text("abd"), Int(5)}})});
  Run(native, batch);
  const auto *stage= Staged("words");
  const auto rows= stage ? Read(*stage) : std::vector<Row>();
  Check(rows.size() == 3 && stage->keys.size() == 3, "text key: three staged rows");
  Check(rows.size() == 3 && rows[0].value == duckdb::Value::INTEGER(2) && rows[1].value == duckdb::Value::INTEGER(4) &&
            rows[1].key == duckdb::Value(long_key) && rows[2].key == duckdb::Value("abd"),
        "text key: each key keeps its later image");
}

void CountedPerTable(myduck::NativeBatch &native)
{
  const uint64_t folds= Folds();
  Batch batch;
  batch.Add(numbers, {Write(numbers, {{Int(1), Text("a")}, {Int(1), Text("b")}, {Int(2), Text("c")},
                                      {Int(2), Text("d")}, {Int(2), Text("e")}})});
  batch.Add(words, {Write(words, {{Text("k"), Int(1)}, {Text("k"), Int(2)}})});
  Run(native, batch);
  Check(Folds() - folds == 4, "two tables: four folded rows");
}
}

void StageCatalogOwnership()
{
  auto claim= [](duckdb::Connection &con, std::string &error) {
    con.BeginTransaction();
    bool failed= myduck::ClaimStageCatalog(con, error);
    con.Commit();
    return failed;
  };
  duckdb::Connection connection(*database);
  for (const char *statement : {"ATTACH ':memory:' AS cdc_stage", "CREATE TABLE cdc_stage.main.existing (id INTEGER)",
                                "INSERT INTO cdc_stage.main.existing VALUES (1)"})
    Check(!connection.Query(statement)->HasError(), std::string("setup: ") + statement);
  std::string error;
  Check(claim(connection, error) && !error.empty(), "a foreign cdc_stage is refused");
  auto kept= connection.Query("SELECT count(*) FROM cdc_stage.main.existing");
  Check(!kept->HasError() && kept->Fetch()->GetValue(0, 0).GetValue<int64_t>() == 1,
        "the table of a foreign cdc_stage is untouched");
  Check(!connection.Query("DETACH cdc_stage")->HasError(), "detach the foreign cdc_stage");
  error.clear();
  Check(!claim(connection, error) && error.empty(), "a missing cdc_stage is created");
  Check(!connection.Query("CREATE TABLE cdc_stage.main.existing (id INTEGER)")->HasError(),
        "the claimed cdc_stage takes tables");
  Check(!claim(connection, error) && error.empty(),
        "the catalog created by the data transfer is claimed again");
  connection.BeginTransaction();
  Check(!myduck::ClaimStageCatalog(connection, error), "pin the catalog for cleanup");
  duckdb::Connection replacement(*database);
  for (const char *statement : {"DETACH cdc_stage", "ATTACH ':memory:' AS cdc_stage",
                                "CREATE TABLE cdc_stage.main.existing (id INTEGER)",
                                "INSERT INTO cdc_stage.main.existing VALUES (2)"})
    Check(!replacement.Query(statement)->HasError(), std::string("replace: ") + statement);
  Check(!connection.Query("DROP TABLE IF EXISTS cdc_stage.main.existing")->HasError(), "clean the pinned catalog");
  connection.Commit();
  error.clear();
  Check(claim(connection, error) && !error.empty(),
        "a database attached in place of the claimed one is refused");
  kept= connection.Query("SELECT id FROM cdc_stage.main.existing");
  Check(!kept->HasError() && kept->Fetch()->GetValue(0, 0).GetValue<int32_t>() == 2,
        "the table of the replacing database is untouched");
  Check(!connection.Query("DETACH cdc_stage")->HasError(), "detach the replacing cdc_stage");
  error.clear();
  Check(!claim(connection, error) && error.empty(), "cdc_stage is created again");

  duckdb::DuckDB restarted(nullptr);
  duckdb::Connection fresh(restarted);
  Check(!fresh.Query("ATTACH ':memory:' AS cdc_stage")->HasError(), "attach a foreign cdc_stage to a new instance");
  Check(claim(fresh, error) && !error.empty(),
        "ownership does not carry over to another DuckDB instance");
}

void ForeignKeyTablesAreNotNative()
{
  duckdb::Connection connection(*database);
  for (const char *statement : {"ATTACH ':memory:' AS unrelated",
                                "CREATE SCHEMA unrelated.test",
                                "CREATE TABLE unrelated.test.numbers (id INTEGER PRIMARY KEY)",
                                "CREATE TABLE unrelated.test.refs (id INTEGER REFERENCES unrelated.test.numbers(id))",
                                "CREATE TABLE test.parents (id INTEGER PRIMARY KEY, v INTEGER)",
                                "CREATE TABLE test.children (id INTEGER, pid INTEGER REFERENCES test.parents(id))"})
    Check(!connection.Query(statement)->HasError(), std::string("setup: ") + statement);
  const std::vector<Column> columns{{false, true}, {false, false}};
  const Table parents{201, "parents", columns}, children{202, "children", columns};
  myduck::NativeBatch native;
  for (const auto &table : {parents, children})
    native.Describe({"test", table.name, {{"id", "", false, true}, {"v", "", false, false}}});
  native.Describe({"test", "numbers", {{"id", "", false, true}, {"v", "utf8mb4", false, false}}});
  const auto prepare= [&](const Table &table, const std::vector<Bytes> &events, std::string &reason) {
    Batch batch;
    batch.Add(table, events);
    batch.Add(numbers, {Write(numbers, {{Int(1), Text("a")}})});
    const char *statements[]= {batch.statements[0].data(), batch.statements[1].data()};
    size_t lengths[]= {batch.statements[0].size(), batch.statements[1].size()};
    duckdb_cdc_effect effect{statements, lengths, 2};
    std::vector<unsigned char> flags(2);
    native.Prepare(&effect, 1, false, flags.data(), flags.size(), reason);
    return flags;
  };
  std::string reason;
  Check(prepare(parents, {Update(parents, {{Int(1), Int(1)}, {Int(1), Int(2)}})}, reason) ==
            std::vector<unsigned char>({0, 1}) && reason.find("FOREIGN KEY") != std::string::npos,
        "a referenced parent is left to the handler, other tables stay native: " + reason);
  reason.clear();
  Check(prepare(children, {Write(children, {{Int(1), Int(1)}})}, reason) == std::vector<unsigned char>({0, 1}) &&
            reason.find("FOREIGN KEY") != std::string::npos,
        "a child is left to the handler: " + reason);
  Check(!connection.Query("DROP TABLE test.children")->HasError(), "drop the child");
  native.Forget();
  for (const auto &table : {parents, numbers})
    native.Describe({"test", table.name, {{"id", "", false, true}, {"v", table.columns[1].text ? "utf8mb4" : "", false, false}}});
  reason.clear();
  Check(prepare(parents, {Write(parents, {{Int(1), Int(1)}})}, reason) == std::vector<unsigned char>({1, 1}),
        "the former parent is native again after the metadata is forgotten: " + reason);
}

extern "C" int32_t duckdb_register_static_extensions(void);

int main()
{
  if (duckdb_register_static_extensions() != 0) return 1;
  database= std::make_unique<duckdb::DuckDB>(nullptr);
  {
    duckdb::Connection connection(*database);
    for (const char *statement : {"SET autoload_known_extensions = true", "CREATE SCHEMA test",
                                  "CREATE TABLE test.numbers (id INTEGER, v VARCHAR)",
                                  "CREATE TABLE test.words (k VARCHAR, v INTEGER)"})
    {
      auto result= connection.Query(statement);
      if (result->HasError())
      {
        std::printf("FAIL setup: %s\n", result->GetError().c_str());
        return 1;
      }
    }
  }
  myduck::NativeBatch native;
  native.Describe({"test", "numbers", {{"id", "", false, true}, {"v", "utf8mb4", false, false}}});
  native.Describe({"test", "words", {{"k", "utf8mb4", false, true}, {"v", "", false, false}}});
  SameKeyFolds(native);
  NonAdjacentStays(native);
  InsertThenDelete(native);
  DeleteThenInsert(native);
  UpdateInPlace(native);
  UpdateMovesKey(native);
  NullsAreOverwritten(native);
  FoldIntoFlushedChunk(native);
  TextKeys(native);
  CountedPerTable(native);
  StageCatalogOwnership();
  ForeignKeyTablesAreNotNative();
  if (failures)
  {
    std::printf("%d check(s) failed\n", failures);
    return 1;
  }
  std::printf("dt_native_stage_test: all checks passed\n");
  return 0;
}
