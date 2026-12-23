#include <my_global.h>

#undef UNKNOWN

#include "duckdb.hpp"
#include "duckdb/catalog/catalog_entry/sequence_catalog_entry.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/transaction/duck_transaction.hpp"
#include "duckdb/transaction/undo_buffer.hpp"

#include <mutex>
#include <vector>

#define USAGE_SYMBOL                                                           \
  "_ZN6duckdb15DuckTransaction17PushSequenceUsageERNS_20SequenceCatalogEnt"    \
  "ryERKNS_12SequenceDataE"

namespace myduck
{

template <class Tag, typename Tag::type Member>
struct RevealUsage
{
  friend typename Tag::type member(Tag) { return Member; }
};

struct TransactionUndo
{
  using type= duckdb::UndoBuffer duckdb::DuckTransaction::*;
  friend type member(TransactionUndo);
};
struct UsageLock
{
  using type= duckdb::mutex duckdb::DuckTransaction::*;
  friend type member(UsageLock);
};
struct Usage
{
  using type= duckdb::reference_map_t<
      duckdb::SequenceCatalogEntry,
      duckdb::reference<duckdb::SequenceValue>> duckdb::DuckTransaction::*;
  friend type member(Usage);
};
template struct RevealUsage<TransactionUndo,
                            &duckdb::DuckTransaction::undo_buffer>;
template struct RevealUsage<UsageLock, &duckdb::DuckTransaction::sequence_lock>;
template struct RevealUsage<Usage, &duckdb::DuckTransaction::sequence_usage>;

class PinnedEntries : public duckdb::ClientContextState
{
  std::mutex m_mutex;
  std::vector<duckdb::UndoBufferReference> m_entries;

  void release()
  {
    std::lock_guard<std::mutex> guard(m_mutex);
    m_entries.clear();
  }

public:
  void keep(duckdb::UndoBufferReference entry)
  {
    std::lock_guard<std::mutex> guard(m_mutex);
    m_entries.push_back(std::move(entry));
  }
  void TransactionCommit(duckdb::MetaTransaction &,
                         duckdb::ClientContext &) override
  {
    release();
  }
  void TransactionRollback(duckdb::MetaTransaction &,
                           duckdb::ClientContext &) override
  {
    release();
  }
};

void note_sequence_usage(duckdb::DuckTransaction *transaction,
                         duckdb::SequenceCatalogEntry &sequence,
                         const duckdb::SequenceData &data)
    asm("__wrap_" USAGE_SYMBOL);

void note_sequence_usage(duckdb::DuckTransaction *transaction,
                         duckdb::SequenceCatalogEntry &sequence,
                         const duckdb::SequenceData &data)
{
  duckdb::lock_guard<duckdb::mutex> guard((*transaction).*member(UsageLock()));
  auto &usage= (*transaction).*member(Usage());
  auto known= usage.find(sequence);
  if (known == usage.end())
  {
    auto entry= ((*transaction).*member(TransactionUndo()))
                    .CreateEntry(duckdb::UndoFlags::SEQUENCE_VALUE,
                                 sizeof(duckdb::SequenceValue));
    auto *value= reinterpret_cast<duckdb::SequenceValue *>(entry.GetDataMutable());
    value->entry= &sequence;
    if (auto context= transaction->context.lock())
      context->registered_state
          ->GetOrCreate<PinnedEntries>("mdb_pinned_sequence_values")
          ->keep(std::move(entry));
    known= usage.emplace(sequence, *value).first;
  }
  duckdb::SequenceValue &value= known->second.get();
  value.usage_count= data.usage_count;
  value.counter= data.counter;
  value.has_last_value= data.last_value.has_value();
  value.last_value= data.last_value.value_or(0);
}

} // namespace myduck
