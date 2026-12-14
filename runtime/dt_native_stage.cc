// <my_global.h> must come first: on MariaDB 11.4 field.h -> mysqld.h pulls
// sql_basic_types.h, which uses ulonglong/int64 before my_global.h defines them.
#include <my_global.h>

#include "dt_native_stage.h"
// The stage counters live next to the two halves of a commit's stage work; this file adds the rows
// it puts into the stage.
#include "duckdb_context.h"
#include "duckdb_manager.h"
#include "duckdb_types.h"
#include "dt_stage.h"
#include "dt_stage_rows.h"
#include "dt_experiments.h"

#include <cstring>
#include <limits>
#include <set>
#include <shared_mutex>
#include <stdexcept>

namespace myduck
{
namespace
{
using duckdb::LogicalTypeId;

enum class Kind : uint8_t { Integer, Float, Double, Text };

struct Slot
{
  Kind kind;
  uint8_t width;
  uint8_t length_bytes;
  bool is_unsigned;
  bool primary;
  LogicalTypeId target;
};

struct Ref { const uint8_t *data; uint32_t size; bool null; };

uint64_t Little(const uint8_t *p, unsigned n)
{
  uint64_t v = 0;
  for (unsigned i = 0; i < n; ++i) v |= uint64_t(p[i]) << (8 * i);
  return v;
}
uint64_t Packed(const uint8_t *&p, const uint8_t *end)
{
  if (p >= end) throw std::runtime_error("CDC native: truncated packed integer");
  uint8_t first = *p++;
  if (first < 251) return first;
  unsigned n = first == 252 ? 2 : first == 253 ? 3 : first == 254 ? 8 : 0;
  if (!n || size_t(end - p) < n) throw std::runtime_error("CDC native: invalid packed integer");
  uint64_t v = Little(p, n);
  p += n;
  return v;
}
bool Utf8(const std::string &charset)
{
  return charset == "utf8mb4" || charset == "utf8mb3" || charset == "utf8" || charset == "ascii";
}
unsigned TargetWidth(LogicalTypeId id, bool &is_unsigned)
{
  switch (id)
  {
  case LogicalTypeId::TINYINT: is_unsigned = false; return 1;
  case LogicalTypeId::SMALLINT: is_unsigned = false; return 2;
  case LogicalTypeId::INTEGER: is_unsigned = false; return 4;
  case LogicalTypeId::BIGINT: is_unsigned = false; return 8;
  case LogicalTypeId::UTINYINT: is_unsigned = true; return 1;
  case LogicalTypeId::USMALLINT: is_unsigned = true; return 2;
  case LogicalTypeId::UINTEGER: is_unsigned = true; return 4;
  case LogicalTypeId::UBIGINT: is_unsigned = true; return 8;
  default: return 0;
  }
}
}

struct NativePlan
{
  std::string database, table, body, pk_list, col_list;
  std::vector<Slot> slots;
  std::vector<std::string> pk_names;
  std::vector<bool> pk_text;
  duckdb::vector<duckdb::LogicalType> types;
  bool supported = false;
  bool single_int = false;
  size_t int_slot = 0;
  std::string reason;
};

static bool SamePlan(const NativePlan &a, const NativePlan &b)
{
  if (a.slots.size() != b.slots.size() || a.types != b.types) return false;
  for (size_t c = 0; c < a.slots.size(); ++c)
    if (a.slots[c].kind != b.slots[c].kind || a.slots[c].width != b.slots[c].width ||
        a.slots[c].length_bytes != b.slots[c].length_bytes || a.slots[c].is_unsigned != b.slots[c].is_unsigned ||
        a.slots[c].primary != b.slots[c].primary)
      return false;
  return true;
}

struct NativeBatch::Impl
{
  std::map<std::pair<std::string, std::string>, NativeTableMeta> meta;
  std::map<uint64_t, std::shared_ptr<NativePlan>> plans;
  std::shared_ptr<duckdb::Connection> connection;
  bool checksum = false;
  // Guards meta, plans and checksum. Today the plugin keeps every write on the applier thread, and
  // it joins its inject workers before Prepare(), so nothing races here; the invariant is not
  // written down anywhere in the plugin, and Inject() does run on several workers at once, so the
  // members are protected rather than left to that discipline. Readers take the lock shared, a
  // writer takes it exclusively.
  mutable std::shared_mutex mutex;

  std::shared_ptr<NativePlan> Build(const uint8_t *event, size_t end)
  {
    auto plan = std::make_shared<NativePlan>();
    const uint8_t *p = event + 19 + 8, *stop = event + end;
    auto name = [&]() {
      if (p >= stop) throw std::runtime_error("CDC native: truncated table map");
      size_t length = *p++;
      if (size_t(stop - p) < length + 1) throw std::runtime_error("CDC native: truncated table map");
      std::string out(reinterpret_cast<const char *>(p), length);
      p += length + 1;
      return out;
    };
    plan->database = name();
    plan->table = name();
    plan->body.assign(reinterpret_cast<const char *>(event + 19), end - 19);
    auto found = meta.find({plan->database, plan->table});
    if (found == meta.end()) { plan->reason = "no column metadata"; return plan; }
    const auto &columns = found->second.columns;
    uint64_t count = Packed(p, stop);
    if (count != columns.size() || size_t(stop - p) < count) { plan->reason = "column count mismatch"; return plan; }
    const uint8_t *types = p;
    p += count;
    Packed(p, stop);
    if (!connection) connection = DuckdbManager::CreateConnection();
    auto shape = connection->Query("SELECT * FROM " + quote_duckdb_identifier(plan->database) + "." +
                                   quote_duckdb_identifier(plan->table) + " LIMIT 0");
    if (shape->HasError() || shape->GetTypes().size() != count) { plan->reason = "target table shape mismatch"; return plan; }
    plan->types = shape->GetTypes();
    for (uint64_t i = 0; i < count; ++i)
    {
      const auto &column = columns[i];
      const auto target = plan->types[i].id();
      Slot slot{Kind::Integer, 0, 0, false, column.primary, target};
      const unsigned type = types[i];
      bool target_unsigned = false;
      const unsigned target_width = TargetWidth(target, target_unsigned);
      switch (type)
      {
      case 1: case 2: case 9: case 3: case 8:
        slot.width = type == 1 ? 1 : type == 2 ? 2 : type == 9 ? 3 : type == 3 ? 4 : 8;
        slot.is_unsigned = column.is_unsigned;
        if (!target_width || target_width < slot.width || target_unsigned != column.is_unsigned)
          plan->reason = "integer column " + column.name + " has an unsupported target type";
        break;
      case 4:
        if (size_t(stop - p) < 1) throw std::runtime_error("CDC native: truncated metadata");
        slot.kind = Kind::Float;
        if (*p++ != 4 || target != LogicalTypeId::FLOAT) plan->reason = "float column " + column.name;
        break;
      case 5:
        if (size_t(stop - p) < 1) throw std::runtime_error("CDC native: truncated metadata");
        slot.kind = Kind::Double;
        if (*p++ != 8 || target != LogicalTypeId::DOUBLE) plan->reason = "double column " + column.name;
        break;
      case 15:
      {
        if (size_t(stop - p) < 2) throw std::runtime_error("CDC native: truncated metadata");
        slot.kind = Kind::Text;
        slot.length_bytes = Little(p, 2) > 255 ? 2 : 1;
        p += 2;
        if (target != LogicalTypeId::VARCHAR || !Utf8(column.charset)) plan->reason = "string column " + column.name;
        break;
      }
      case 254:
      {
        if (size_t(stop - p) < 2) throw std::runtime_error("CDC native: truncated metadata");
        const unsigned b0 = p[0], b1 = p[1];
        p += 2;
        unsigned real = b0, max_length = b1;
        if ((b0 & 0x30) != 0x30) { real = b0 | 0x30; max_length = (((b0 & 0x30) ^ 0x30) << 4) | b1; }
        slot.kind = Kind::Text;
        slot.length_bytes = max_length > 255 ? 2 : 1;
        if (real != 254 || target != LogicalTypeId::VARCHAR || !Utf8(column.charset))
          plan->reason = "string column " + column.name;
        break;
      }
      case 252:
        if (size_t(stop - p) < 1) throw std::runtime_error("CDC native: truncated metadata");
        slot.kind = Kind::Text;
        slot.length_bytes = *p++;
        if (slot.length_bytes < 1 || slot.length_bytes > 4 || target != LogicalTypeId::VARCHAR || !Utf8(column.charset))
          plan->reason = "text column " + column.name;
        break;
      default:
        plan->reason = "column " + column.name + " has binlog type " + std::to_string(type);
      }
      if (!plan->reason.empty()) return plan;
      plan->slots.push_back(slot);
      if (i) plan->col_list += ", ";
      plan->col_list += quote_duckdb_identifier(column.name);
      if (column.primary)
      {
        if (!plan->pk_list.empty()) plan->pk_list += ", ";
        plan->pk_list += quote_duckdb_identifier(column.name);
        plan->pk_names.push_back(quote_duckdb_identifier(column.name));
        plan->pk_text.push_back(!duckdb::StringType::GetCollation(plan->types[i]).empty());
      }
    }
    if (plan->pk_list.empty()) { plan->reason = "no primary key"; return plan; }
    size_t primary_count= 0, primary_slot= 0;
    for (size_t c= 0; c < plan->slots.size(); ++c)
      if (plan->slots[c].primary)
      {
        ++primary_count;
        primary_slot= c;
      }
    plan->single_int= primary_count == 1 && plan->slots[primary_slot].kind == Kind::Integer;
    plan->int_slot= primary_slot;
    plan->types.push_back(duckdb::LogicalType::BOOLEAN);
    plan->types.push_back(duckdb::LogicalType::BIGINT);
    plan->types.push_back(duckdb::LogicalType::BIGINT);
    plan->supported = true;
    return plan;
  }
};

NativeBatch::NativeBatch() : impl_(std::make_unique<Impl>()) {}
NativeBatch::~NativeBatch() = default;
bool NativeBatch::Known(const std::string &database, const std::string &table) const
{
  std::shared_lock<std::shared_mutex> guard(impl_->mutex);
  return impl_->meta.count({database, table}) != 0;
}
void NativeBatch::Describe(NativeTableMeta meta)
{
  auto key = std::make_pair(meta.database, meta.table);
  std::unique_lock<std::shared_mutex> guard(impl_->mutex);
  impl_->meta[std::move(key)] = std::move(meta);
}
void NativeBatch::Forget()
{
  std::unique_lock<std::shared_mutex> guard(impl_->mutex);
  impl_->meta.clear();
  impl_->plans.clear();
}

static bool FullImage(const uint8_t *event, size_t size, unsigned type)
{
  const uint8_t *p = event + 27, *stop = event + size;
  if (type >= 30)
  {
    if (size_t(stop - p) < 2) throw std::runtime_error("CDC native: invalid row event header");
    const size_t extra = Little(p, 2);
    if (extra < 2 || size_t(stop - p) < extra) throw std::runtime_error("CDC native: invalid row event header");
    p += extra;
  }
  const size_t count = Packed(p, stop), bitmap = (count + 7) / 8;
  const bool update = type == 24 || type == 31;
  if (size_t(stop - p) < bitmap * (update ? 2 : 1)) throw std::runtime_error("CDC native: truncated row event");
  for (unsigned map = 0; map < (update ? 2U : 1U); ++map, p += bitmap)
    for (size_t c = 0; c < count; ++c)
      if (!(p[c / 8] & (1 << (c % 8)))) return false;
  return true;
}

bool NativeBatch::Prepare(const duckdb_cdc_effect *effects, size_t count, bool checksum, unsigned char *flags,
                          size_t flag_count, std::string &reason)
{
  auto &s = *impl_;
  std::unique_lock<std::shared_mutex> guard(s.mutex);
  s.checksum = checksum;
  if (s.plans.size() > 256) s.plans.clear();
  const size_t trailer = checksum ? 4 : 0;
  using TableName = std::pair<std::string, std::string>;
  struct Statement
  {
    bool ok = true;
    std::vector<TableName> tables;
  };
  std::vector<Statement> statements;
  std::set<TableName> excluded;
  auto exclude = [&](Statement &statement, const std::string &why) {
    if (statement.ok && reason.empty()) reason = why;
    statement.ok = false;
  };
  for (size_t e = 0; e < count; ++e)
    for (size_t k = 0; k < effects[e].count; ++k)
    {
      statements.emplace_back();
      auto &current = statements.back();
      const char *statement = effects[e].statements[k];
      const size_t length = effects[e].lengths[k];
      size_t offset = 0;
      while (offset < length)
      {
        if (length - offset < 27 + trailer) throw std::runtime_error("CDC native: truncated event");
        const auto *event = reinterpret_cast<const uint8_t *>(statement) + offset;
        const size_t size = Little(event + 9, 4);
        if (size < 27 + trailer || size > length - offset) throw std::runtime_error("CDC native: invalid event size");
        const unsigned type = event[4];
        if (type == 19)
        {
          const uint64_t id = Little(event + 19, 6);
          auto found = s.plans.find(id);
          if (found == s.plans.end() || found->second->body.size() != size - trailer - 19 ||
              std::memcmp(found->second->body.data(), event + 19, size - trailer - 19) != 0)
          {
            auto plan = s.Build(event, size - trailer);
            if (found != s.plans.end())
            {
              excluded.insert({found->second->database, found->second->table});
              exclude(current, "table id reused for a different table map");
            }
            s.plans[id] = plan;
            found = s.plans.find(id);
          }
          current.tables.emplace_back(found->second->database, found->second->table);
          if (!found->second->supported)
            exclude(current, found->second->database + "." + found->second->table + ": " + found->second->reason);
        }
        else if (type != 23 && type != 24 && type != 25 && type != 30 && type != 31 && type != 32)
          exclude(current, "event type " + std::to_string(type));
        else if (!FullImage(event, size - trailer, type))
          exclude(current, "partial row image");
        offset += size;
      }
      if (!current.ok)
        for (const auto &table : current.tables) excluded.insert(table);
    }
  if (flag_count != statements.size()) throw std::runtime_error("CDC native: statement count mismatch");
  for (bool changed = true; changed;)
  {
    changed = false;
    for (auto &statement : statements)
    {
      if (!statement.ok) continue;
      bool touches = false;
      for (const auto &table : statement.tables)
        if (excluded.count(table)) { touches = true; break; }
      if (!touches) continue;
      statement.ok = false;
      for (const auto &table : statement.tables) excluded.insert(table);
      changed = true;
    }
  }
  bool all = true;
  for (size_t i = 0; i < statements.size(); ++i)
  {
    flags[i] = statements[i].ok ? 1 : 0;
    all = all && statements[i].ok;
  }
  return all;
}

namespace
{
struct Sink
{
  std::shared_ptr<NativePlan> plan;
  std::shared_ptr<StageRows> out;
  std::unique_ptr<duckdb::DataChunk> chunk;
  std::string key_buffer;
  duckdb::idx_t rows = 0, capacity = 0;
  uint64_t emitted = 0;
  bool arena = false;
  bool int_key = false;
  bool dedup_counted = false;
  bool dedup = false;
  std::deque<std::string> key_store;
  std::unordered_map<std::string_view, std::pair<uint32_t, uint32_t>> seen;

  void NewChunk()
  {
    if (!capacity)
    {
      const uint64_t wanted= myduck::CdcExpChunkRows();
      capacity= wanted ? std::min<uint64_t>(wanted, STANDARD_VECTOR_SIZE) : 128;
      if (wanted)
        cdc_stage_counters.chunk_rows_runs.fetch_add(1, std::memory_order_relaxed);
    }
    else if (capacity < STANDARD_VECTOR_SIZE)
      capacity= std::min<duckdb::idx_t>(capacity * 2, STANDARD_VECTOR_SIZE);
    cdc_stage_counters.stage_chunk_allocs.fetch_add(1, std::memory_order_relaxed);
    chunk = std::make_unique<duckdb::DataChunk>();
    chunk->Initialize(duckdb::Allocator::DefaultAllocator(), plan->types, capacity);
  }
  void Flush()
  {
    if (!rows) return;
    chunk->SetChildCardinality(rows);
    out->chunks.push_back(std::move(chunk));
    cdc_stage_counters.stage_chunk_rows.fetch_add(rows, std::memory_order_relaxed);
    rows = 0;
  }
  void AddKey(const std::vector<Ref> &refs)
  {
    std::string &key= key_buffer;
    key.clear();
    if (int_key)
    {
      const auto &ref = refs[plan->int_slot];
      key.push_back(ref.null ? '\0' : '\1');
      if (!ref.null)
        key.append(reinterpret_cast<const char *>(ref.data), ref.size);
      return;
    }
    const auto &slots = plan->slots;
    for (size_t c = 0; c < slots.size(); ++c)
    {
      if (!slots[c].primary) continue;
      const auto &ref = refs[c];
      if (ref.null) { key.push_back('\0'); continue; }
      key.push_back('\1');
      if (slots[c].kind == Kind::Float || slots[c].kind == Kind::Double)
      {
        if (slots[c].kind == Kind::Float)
        {
          float v;
          std::memcpy(&v, ref.data, 4);
          if (v == 0) v = 0;
          if (v != v) v = std::numeric_limits<float>::quiet_NaN();
          key.append(reinterpret_cast<const char *>(&v), 4);
        }
        else
        {
          double v;
          std::memcpy(&v, ref.data, 8);
          if (v == 0) v = 0;
          if (v != v) v = std::numeric_limits<double>::quiet_NaN();
          key.append(reinterpret_cast<const char *>(&v), 8);
        }
        continue;
      }
      const uint32_t size = ref.size;
      key.append(reinterpret_cast<const char *>(&size), 4);
      key.append(reinterpret_cast<const char *>(ref.data), size);
    }
  }
  void StoreKey()
  {
    if (out->keys_in_arena)
    {
      const uint64_t offset= out->key_arena.size();
      out->key_arena.append(key_buffer);
      out->key_index.emplace_back(offset, static_cast<uint32_t>(key_buffer.size()));
    }
    else
    {
      out->keys.push_back(std::move(key_buffer));
      key_buffer.clear();
    }
  }
  // The collapse of a batch keeps a copy of every key in key_store, because the map that finds the
  // repeats holds views into it and a vector of strings moves them on growth. That copy is the one
  // the map reads, so the stored key is appended from it and never moved out.
  void StoreKeyCopy(const std::string &key)
  {
    if (out->keys_in_arena)
    {
      const uint64_t offset= out->key_arena.size();
      out->key_arena.append(key);
      out->key_index.emplace_back(offset, static_cast<uint32_t>(key.size()));
    }
    else
      out->keys.push_back(key);
  }
  void Emit(const std::vector<Ref> &refs, bool marker, uint64_t row_no)
  {
    const auto &slots = plan->slots;
    if (!chunk) NewChunk();
    const duckdb::idx_t r = rows;
    AddKey(refs);
    if (dedup)
    {
      auto found = seen.find(std::string_view(key_buffer));
      if (found != seen.end())
      {
        if (!dedup_counted)
        {
          cdc_stage_counters.dedup_batch_runs.fetch_add(1, std::memory_order_relaxed);
          dedup_counted= true;
        }
        auto &target = found->second.first < out->chunks.size() ? *out->chunks[found->second.first]
                                                                : *chunk;
        WriteRow(target, found->second.second, refs, marker, row_no, true);
        cdc_stage_counters.dedup_batch_rows.fetch_add(1, std::memory_order_relaxed);
        return;
      }
      key_store.emplace_back(key_buffer);
      seen.emplace(std::string_view(key_store.back()),
                   std::make_pair(static_cast<uint32_t>(out->chunks.size()),
                                  static_cast<uint32_t>(rows)));
      StoreKeyCopy(key_store.back());
      WriteRow(*chunk, rows, refs, marker, row_no, false);
      ++emitted;
      if (++rows == chunk->GetCapacity()) Flush();
      return;
    }
    StoreKey();
    WriteRow(*chunk, rows, refs, marker, row_no, false);
    ++emitted;
    if (++rows == chunk->GetCapacity()) Flush();
  }
  void WriteRow(duckdb::DataChunk &target, duckdb::idx_t r, const std::vector<Ref> &refs,
                bool marker, uint64_t row_no, bool overwrite)
  {
    const auto &slots = plan->slots;
    for (size_t c = 0; c < slots.size(); ++c)
    {
      const auto &slot = slots[c];
      auto &vector = target.data[c];
      const auto &ref = refs[c];
      if (ref.null || (marker && !slot.primary))
      {
        duckdb::FlatVector::SetNull(vector, r, true);
        continue;
      }
      if (overwrite)
        duckdb::FlatVector::SetNull(vector, r, false);
      switch (slot.kind)
      {
      case Kind::Integer:
      {
        uint64_t raw = Little(ref.data, slot.width);
        if (!slot.is_unsigned && slot.width < 8 && (raw >> (slot.width * 8 - 1)) & 1)
          raw |= ~uint64_t(0) << (slot.width * 8);
        switch (slot.target)
        {
        case LogicalTypeId::TINYINT: duckdb::FlatVector::GetDataMutable<int8_t>(vector)[r] = int8_t(raw); break;
        case LogicalTypeId::SMALLINT: duckdb::FlatVector::GetDataMutable<int16_t>(vector)[r] = int16_t(raw); break;
        case LogicalTypeId::INTEGER: duckdb::FlatVector::GetDataMutable<int32_t>(vector)[r] = int32_t(raw); break;
        case LogicalTypeId::BIGINT: duckdb::FlatVector::GetDataMutable<int64_t>(vector)[r] = int64_t(raw); break;
        case LogicalTypeId::UTINYINT: duckdb::FlatVector::GetDataMutable<uint8_t>(vector)[r] = uint8_t(raw); break;
        case LogicalTypeId::USMALLINT: duckdb::FlatVector::GetDataMutable<uint16_t>(vector)[r] = uint16_t(raw); break;
        case LogicalTypeId::UINTEGER: duckdb::FlatVector::GetDataMutable<uint32_t>(vector)[r] = uint32_t(raw); break;
        default: duckdb::FlatVector::GetDataMutable<uint64_t>(vector)[r] = raw; break;
        }
        break;
      }
      case Kind::Float:
        std::memcpy(&duckdb::FlatVector::GetDataMutable<float>(vector)[r], ref.data, 4);
        break;
      case Kind::Double:
        std::memcpy(&duckdb::FlatVector::GetDataMutable<double>(vector)[r], ref.data, 8);
        break;
      case Kind::Text:
        duckdb::FlatVector::GetDataMutable<duckdb::string_t>(vector)[r] =
            duckdb::StringVector::AddString(vector, reinterpret_cast<const char *>(ref.data), ref.size);
        break;
      }
    }
    const size_t n = slots.size();
    duckdb::FlatVector::GetDataMutable<bool>(target.data[n])[r] = marker;
    duckdb::FlatVector::GetDataMutable<int64_t>(target.data[n + 1])[r] = int64_t(row_no);
    duckdb::FlatVector::GetDataMutable<int64_t>(target.data[n + 2])[r] = 0;
  }
};

const uint8_t *Image(const NativePlan &plan, const uint8_t *p, const uint8_t *stop, std::vector<Ref> &refs)
{
  const size_t count = plan.slots.size(), bitmap = (count + 7) / 8;
  if (size_t(stop - p) < bitmap) throw std::runtime_error("CDC native: truncated row image");
  const uint8_t *nulls = p;
  p += bitmap;
  for (size_t c = 0; c < count; ++c)
  {
    if (nulls[c / 8] & (1 << (c % 8))) { refs[c] = {nullptr, 0, true}; continue; }
    const auto &slot = plan.slots[c];
    uint32_t size = 0;
    switch (slot.kind)
    {
    case Kind::Integer: size = slot.width; break;
    case Kind::Float: size = 4; break;
    case Kind::Double: size = 8; break;
    case Kind::Text:
      if (size_t(stop - p) < slot.length_bytes) throw std::runtime_error("CDC native: truncated row image");
      size = uint32_t(Little(p, slot.length_bytes));
      p += slot.length_bytes;
      break;
    }
    if (size_t(stop - p) < size) throw std::runtime_error("CDC native: truncated row image");
    refs[c] = {p, size, false};
    p += size;
  }
  return p;
}
}

void NativeBatch::Inject(const duckdb_cdc_effect *effects, size_t first, size_t last, const unsigned char *flags,
                         unsigned worker, uint64_t base, uint64_t generation) const
{
  const auto &s = *impl_;
  std::shared_lock<std::shared_mutex> guard(s.mutex);
  const size_t trailer = s.checksum ? 4 : 0;
  std::map<std::pair<std::string, std::string>, Sink> tables;
  std::map<uint64_t, Sink *> sinks;
  std::vector<Ref> before, after;
  uint64_t row_no = base;
  size_t index = 0;
  for (size_t i = first; i < last; ++i)
    for (size_t k = 0; k < effects[i].count; ++k)
    {
      if (!flags[index++]) continue;
      const char *statement = effects[i].statements[k];
      const size_t length = effects[i].lengths[k];
      size_t offset = 0;
      while (offset < length)
      {
        const auto *event = reinterpret_cast<const uint8_t *>(statement) + offset;
        const size_t size = Little(event + 9, 4);
        const unsigned type = event[4];
        offset += size;
        if (type == 19) continue;
        const uint8_t *p = event + 19, *stop = event + size - trailer;
        const uint64_t id = Little(p, 6);
        p += 8;
        if (type >= 30)
        {
          const size_t extra = Little(p, 2);
          if (extra < 2 || size_t(stop - p) < extra) throw std::runtime_error("CDC native: invalid row event header");
          p += extra;
        }
        auto found = sinks.find(id);
        if (found == sinks.end())
        {
          auto plan = s.plans.find(id);
          if (plan == s.plans.end() || !plan->second->supported)
            throw std::runtime_error("CDC native: row event without a prepared table");
          auto placed = tables.try_emplace({plan->second->database, plan->second->table});
          auto &fresh = placed.first->second;
          if (placed.second)
          {
            fresh.plan = plan->second;
            fresh.out = std::make_shared<StageRows>();
            fresh.out->generation = generation;
            fresh.out->worker = worker;
            fresh.out->types = fresh.plan->types;
            for (size_t c = 0; c < fresh.plan->slots.size(); ++c)
              if (fresh.plan->slots[c].primary) fresh.out->pk_columns.push_back(c);
            fresh.out->pk_names = fresh.plan->pk_names;
            fresh.out->pk_text = fresh.plan->pk_text;
            fresh.arena = myduck::CdcExpKeyArena();
            fresh.int_key = fresh.plan->single_int &&
                            myduck::CdcExpIntKey();
            fresh.dedup = myduck::CdcExpDedupBatch();
            fresh.out->keys_in_arena = fresh.arena;
            fresh.out->int_encoded = fresh.int_key;
            if (fresh.int_key)
              cdc_stage_counters.int_key_runs.fetch_add(1, std::memory_order_relaxed);
            if (fresh.arena)
            {
              cdc_stage_counters.key_arena_runs.fetch_add(1, std::memory_order_relaxed);
            }
          }
          if (!placed.second && !SamePlan(*fresh.plan, *plan->second))
            throw std::runtime_error("CDC native: table metadata changed inside a batch");
          found = sinks.emplace(id, &fresh).first;
        }
        auto &sink = *found->second;
        const auto &plan = *sink.plan;
        const size_t count = plan.slots.size(), bitmap = (count + 7) / 8;
        const uint8_t *cursor = p;
        if (Packed(cursor, stop) != count) throw std::runtime_error("CDC native: row event column count mismatch");
        const bool update = type == 24 || type == 31, erase = type == 25 || type == 32;
        if (size_t(stop - cursor) < bitmap * (update ? 2 : 1)) throw std::runtime_error("CDC native: truncated row event");
        for (unsigned map = 0; map < (update ? 2U : 1U); ++map, cursor += bitmap)
          for (size_t c = 0; c < count; ++c)
            if (!(cursor[c / 8] & (1 << (c % 8)))) throw std::runtime_error("CDC native: partial row image");
        before.resize(count);
        after.resize(count);
        while (cursor < stop)
        {
          cursor = Image(plan, cursor, stop, before);
          if (erase) { sink.Emit(before, true, ++row_no); continue; }
          if (!update) { sink.Emit(before, false, ++row_no); continue; }
          cursor = Image(plan, cursor, stop, after);
          bool moved = false;
          for (size_t c = 0; c < count && !moved; ++c)
            if (plan.slots[c].primary &&
                (before[c].null != after[c].null || before[c].size != after[c].size ||
                 (!before[c].null && std::memcmp(before[c].data, after[c].data, before[c].size) != 0)))
              moved = true;
          if (moved) sink.Emit(before, true, ++row_no);
          sink.Emit(after, false, ++row_no);
        }
      }
    }
  for (auto &entry : tables)
  {
    auto &sink = entry.second;
    sink.Flush();
    if (sink.arena)
      cdc_stage_counters.key_arena_bytes.fetch_add(
          sink.out->key_arena.size() +
              sink.out->key_index.size() * sizeof(std::pair<uint64_t, uint32_t>),
          std::memory_order_relaxed);
    // One addition per stage row: the counter the CDC plugin publishes as its stage rows, kept
    // here because this is the only place where a stage row of the native path exists.
    cdc_stage_counters.StageRows(generation, sink.emitted);
    myduck::CdcStage::RegisterRows(generation, sink.plan->database, sink.plan->table, sink.plan->pk_list,
                                   sink.plan->col_list, sink.out);
  }
}

}
