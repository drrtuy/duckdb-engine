#include <my_global.h>

#include "dt_native_stage.h"
#include "duckdb_context.h"
#include "duckdb_manager.h"
#include "dt_experiments.h"
#include "dt_stage.h"
#include "dt_stage_rows.h"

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

uint64_t Folds() { return myduck::cdc_stage_counters.dedup_batch_rows.load(); }
uint64_t FoldRuns() { return myduck::cdc_stage_counters.dedup_batch_runs.load(); }
uint64_t Allocs() { return myduck::cdc_stage_counters.stage_chunk_allocs.load(); }

const Table numbers{101, "numbers", {{false, true}, {true, false}}};
const Table words{102, "words", {{true, true}, {false, false}}};

void SameKeyFolds(myduck::NativeBatch &native)
{
  const uint64_t folds= Folds(), runs= FoldRuns();
  Batch batch;
  batch.Add(numbers, {Write(numbers, {{Int(1), Text("a")}, {Int(1), Text("b")}})});
  Run(native, batch);
  const auto *stage= Staged("numbers");
  Check(stage != nullptr, "A,A: stage registered");
  if (!stage)
    return;
  const auto rows= Read(*stage);
  Check(rows.size() == 1 && stage->KeyCount() == 1, "A,A: one staged row and one key");
  Check(rows.size() == 1 && rows[0].value == duckdb::Value("b") && !rows[0].marker && rows[0].row_no == 2,
        "A,A: the row holds the second image and its row number");
  Check(Folds() - folds == 1 && FoldRuns() - runs == 1, "A,A: one folded row counted once");
}

void NonAdjacentStays(myduck::NativeBatch &native)
{
  const uint64_t folds= Folds();
  Batch batch;
  batch.Add(numbers, {Write(numbers, {{Int(1), Text("a")}, {Int(2), Text("b")}, {Int(1), Text("c")}})});
  Run(native, batch);
  const auto *stage= Staged("numbers");
  const auto rows= stage ? Read(*stage) : std::vector<Row>();
  Check(rows.size() == 3 && stage->KeyCount() == 3, "A,B,A: three staged rows");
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

void TextKeys(myduck::NativeBatch &native, bool arena)
{
  const my_bool previous= myduck::cdc_exp_key_arena_setting;
  myduck::cdc_exp_key_arena_setting= arena ? TRUE : FALSE;
  const std::string label= arena ? "text key, arena: " : "text key: ";
  const std::string long_key= "a key longer than the inline buffer";
  Batch batch;
  batch.Add(words, {Write(words, {{Text("abc"), Int(1)}, {Text("abc"), Int(2)}, {Text(long_key), Int(3)},
                                  {Text(long_key), Int(4)}, {Text("abd"), Int(5)}})});
  Run(native, batch);
  myduck::cdc_exp_key_arena_setting= previous;
  const auto *stage= Staged("words");
  const auto rows= stage ? Read(*stage) : std::vector<Row>();
  Check(rows.size() == 3 && stage->KeyCount() == 3, label + "three staged rows");
  Check(rows.size() == 3 && rows[0].value == duckdb::Value::INTEGER(2) && rows[1].value == duckdb::Value::INTEGER(4) &&
            rows[1].key == duckdb::Value(long_key) && rows[2].key == duckdb::Value("abd"),
        label + "each key keeps its later image");
  Check(stage && stage->keys_in_arena == arena, label + "keys stored where the switch says");
}

void CountedOncePerTable(myduck::NativeBatch &native)
{
  const uint64_t folds= Folds(), runs= FoldRuns();
  Batch batch;
  batch.Add(numbers, {Write(numbers, {{Int(1), Text("a")}, {Int(1), Text("b")}, {Int(2), Text("c")},
                                      {Int(2), Text("d")}, {Int(2), Text("e")}})});
  batch.Add(words, {Write(words, {{Text("k"), Int(1)}, {Text("k"), Int(2)}})});
  Run(native, batch);
  Check(Folds() - folds == 4, "two tables: four folded rows");
  Check(FoldRuns() - runs == 2, "two tables: one run per stage table");
}

void SwitchOff(myduck::NativeBatch &native)
{
  myduck::cdc_exp_dedup_batch_setting= FALSE;
  const uint64_t folds= Folds(), runs= FoldRuns();
  Batch batch;
  batch.Add(numbers, {Write(numbers, {{Int(1), Text("a")}, {Int(1), Text("b")}})});
  Run(native, batch);
  myduck::cdc_exp_dedup_batch_setting= TRUE;
  const auto *stage= Staged("numbers");
  const auto rows= stage ? Read(*stage) : std::vector<Row>();
  Check(rows.size() == 2 && stage->KeyCount() == 2, "switch off: both images staged");
  Check(Folds() == folds && FoldRuns() == runs, "switch off: nothing counted");
}
}

void ChunkRowsOne(myduck::NativeBatch &native)
{
  const uint64_t folds= Folds(), runs= myduck::cdc_stage_counters.chunk_rows_runs.load();
  myduck::cdc_exp_chunk_rows_setting= 1;
  Batch batch;
  batch.Add(numbers, {Write(numbers, {{Int(1), Text("a")}, {Int(1), Text("b")}, {Int(2), Text("c")}})});
  Run(native, batch);
  myduck::cdc_exp_chunk_rows_setting= 0;
  const auto *stage= Staged("numbers");
  const auto rows= stage ? Read(*stage) : std::vector<Row>();
  Check(stage && stage->chunks.size() == 2 && stage->chunks[0]->GetCapacity() == 1,
        "chunk_rows 1: the first chunk holds one row and the next one is allocated");
  Check(rows.size() == 2 && rows[0].value == duckdb::Value("b") && rows[0].row_no == 2 &&
            rows[1].value == duckdb::Value("c") && rows[1].row_no == 3,
        "chunk_rows 1: the fold rewrites the row of the full chunk");
  Check(Folds() - folds == 1, "chunk_rows 1: one folded row");
  Check(myduck::cdc_stage_counters.chunk_rows_runs.load() - runs == 1, "chunk_rows 1: the switch counted once");
}

void ChunkRowsCapped(myduck::NativeBatch &native)
{
  myduck::cdc_exp_chunk_rows_setting= 65536;
  Batch batch;
  batch.Add(numbers, {Write(numbers, {{Int(1), Text("a")}, {Int(2), Text("b")}})});
  Run(native, batch);
  myduck::cdc_exp_chunk_rows_setting= 0;
  const auto *stage= Staged("numbers");
  Check(stage && stage->chunks.size() == 1 && stage->chunks[0]->GetCapacity() == STANDARD_VECTOR_SIZE,
        "chunk_rows above the vector size: the chunk is capped at the vector size");
}

int main()
{
  database= std::make_unique<duckdb::DuckDB>(nullptr);
  {
    duckdb::Connection connection(*database);
    for (const char *statement : {"CREATE SCHEMA test", "CREATE TABLE test.numbers (id INTEGER, v VARCHAR)",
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
  myduck::cdc_exp_dedup_batch_setting= TRUE;
  SameKeyFolds(native);
  NonAdjacentStays(native);
  InsertThenDelete(native);
  DeleteThenInsert(native);
  UpdateInPlace(native);
  UpdateMovesKey(native);
  NullsAreOverwritten(native);
  FoldIntoFlushedChunk(native);
  ChunkRowsOne(native);
  ChunkRowsCapped(native);
  TextKeys(native, false);
  TextKeys(native, true);
  CountedOncePerTable(native);
  SwitchOff(native);
  if (failures)
  {
    std::printf("%d check(s) failed\n", failures);
    return 1;
  }
  std::printf("dt_native_stage_test: all checks passed\n");
  return 0;
}
