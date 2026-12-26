#include <my_global.h>
#include "log.h"

#undef UNKNOWN

#include "duckdb_commit_order.h"

#include "duckdb.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/sequence_catalog_entry.hpp"
#include "duckdb/common/checksum.hpp"
#include "duckdb/common/enums/wal_type.hpp"
#include "duckdb/common/serializer/binary_deserializer.hpp"
#include "duckdb/common/serializer/buffered_file_reader.hpp"
#include "duckdb/common/serializer/memory_stream.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/planner/extension_callback.hpp"
#include "duckdb/storage/storage_manager.hpp"
#include "duckdb/storage/wal_entry.hpp"
#include "duckdb/storage/write_ahead_log.hpp"
#include "duckdb/transaction/duck_transaction.hpp"
#include "duckdb/transaction/meta_transaction.hpp"

#include "duckdb_checkpoint.h"
#include "duckdb_config.h"
#include "duckdb_manager.h"

#include <chrono>
#include <fcntl.h>
#include <unistd.h>

namespace myduck
{

static const char MARKER[]= "mdb_commit_order";

/** The database with the tables of MariaDB, see create_commit_marker() */
static duckdb::AttachedDatabase *main_database;

/* ----- CommitFile ----- */

/* The first line is written over, so it always has the same length */
static std::string first_line(uint64_t ticket)
{
  char line[40];
  snprintf(line, sizeof(line), "decided %020llu\n", (unsigned long long) ticket);
  return line;
}

bool CommitFile::open(const std::string &path)
{
  close();
  m_path= path;
  m_decided= 0;
  m_decisions.clear();
  m_file= ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0660);
  if (m_file < 0)
  {
    sql_print_error("DuckDB: cannot open %s: %s", path.c_str(),
                    strerror(errno));
    return true;
  }
  std::string text;
  char buffer[4096];
  ssize_t length;
  while ((length= pread(m_file, buffer, sizeof(buffer), text.size())) > 0)
    text.append(buffer, length);
  if (length < 0)
  {
    sql_print_error("DuckDB: cannot read %s: %s", path.c_str(),
                    strerror(errno));
    return true;
  }
  if (text.empty())
    return store_decided(0);

  const auto lines= duckdb::StringUtil::Split(text, '\n');
  unsigned long long ticket;
  if (sscanf(lines[0].c_str(), "decided %20llu", &ticket) != 1)
  {
    sql_print_error("DuckDB: %s is damaged", path.c_str());
    return true;
  }
  m_decided= ticket;
  char decision;
  /* A line that a crash has cut off was not reported to MariaDB */
  for (size_t i= 1; i + (text.back() == '\n' ? 0 : 1) < lines.size(); i++)
    if (sscanf(lines[i].c_str(), "%c %llu", &decision, &ticket) == 2)
      m_decisions[ticket]= decision == 'c';
  return false;
}

void CommitFile::close()
{
  if (m_file >= 0)
    ::close(m_file);
  m_file= -1;
}

bool CommitFile::store_decided(uint64_t ticket)
{
  const std::string line= first_line(ticket);
  if (pwrite(m_file, line.data(), line.size(), 0) != (ssize_t) line.size() ||
      (!m_decisions.empty() && ftruncate(m_file, line.size())) ||
      fdatasync(m_file))
  {
    sql_print_error("DuckDB: cannot write %s: %s", m_path.c_str(),
                    strerror(errno));
    return true;
  }
  m_decided= ticket;
  m_decisions.clear();
  return false;
}

bool CommitFile::add_decision(uint64_t ticket, bool commit)
{
  const std::string line=
      (commit ? "c " : "r ") + std::to_string(ticket) + "\n";
  if (lseek(m_file, 0, SEEK_END) < 0 ||
      write(m_file, line.data(), line.size()) != (ssize_t) line.size() ||
      fdatasync(m_file))
  {
    sql_print_error("DuckDB: cannot write %s: %s", m_path.c_str(),
                    strerror(errno));
    return true;
  }
  m_decisions[ticket]= commit;
  return false;
}

/* ----- CommitOrder ----- */

void CommitOrder::start(uint64_t last_ticket, CommitFile *file)
{
  std::lock_guard<std::mutex> guard(m_mutex);
  m_last_ticket= last_ticket;
  m_file= file;
}

void AppliedRows::begin_statement(bool is_first, bool applied)
{
  if (is_first)
  {
    m_known= true;
    m_changed.clear();
    m_needed.clear();
  }
  if (!applied)
    set_unknown();
}

void AppliedRows::set_unknown()
{
  m_known= false;
  m_changed.clear();
  m_needed.clear();
}

void AppliedRows::add(const std::vector<uint64_t> &keys)
{
  if (!m_known)
    return;
  if (m_changed.size() + keys.size() > MOST)
  {
    set_unknown();
    return;
  }
  m_changed.insert(m_changed.end(), keys.begin(), keys.end());
  m_needed.insert(m_needed.end(), keys.begin(), keys.end());
}

void AppliedRows::add_without_key(uint64_t table, bool is_new)
{
  for (auto *rows : {&m_changed, &m_needed})
    if (m_known && (rows == &m_changed || !is_new) &&
        (rows->empty() || rows->back() != table))
      rows->push_back(table);
}

void AppliedRows::sort()
{
  std::sort(m_changed.begin(), m_changed.end());
  std::sort(m_needed.begin(), m_needed.end());
}

bool AppliedRows::need(const AppliedRows &earlier) const
{
  auto needed= m_needed.begin();
  for (auto changed= earlier.m_changed.begin();
       changed != earlier.m_changed.end() && needed != m_needed.end();)
    if (*changed == *needed)
      return true;
    else if (*changed < *needed)
      changed++;
    else
      needed++;
  return false;
}

static bool depends(const Dependencies &later, const Dependencies &earlier,
                    uint64_t earlier_ticket)
{
  if (later.keys.needs_parent && earlier.keys.needs_free)
    return true;
  if (later.rows.are_known() && earlier.rows.are_known())
    return (later.deletes && earlier.frees_parents) ||
           later.rows.need(earlier.rows);
  return earlier_ticket <= later.seen ||
         (later.keys.needs_free && earlier.keys.frees);
}

uint64_t CommitOrder::begin(duckdb::ClientContext &context,
                            Dependencies dependencies)
{
  dependencies.rows.sort();
  std::unique_lock<std::mutex> lock(m_mutex);
  for (;;)
  {
    if (!m_committing && !m_closed)
      break;
    /* Only a checkpoint is in the way: has it begun a new log already? */
    if (!m_committing && m_closed == 1 && m_new_log)
    {
      const auto has_new_log= m_new_log;
      lock.unlock();
      const bool may_begin= has_new_log();
      lock.lock();
      if (may_begin && !m_committing && m_closed == 1 && m_new_log)
        break;
      if (!may_begin && m_new_log)
        m_may_begin.wait_for(lock, std::chrono::milliseconds(1));
      continue;
    }
    m_may_begin.wait(lock);
  }
  m_committing= true;
  m_committing_context= &context;
  uint64_t depends_on= 0;
  for (const auto &earlier : m_undecided)
    if (depends(dependencies, earlier.second.dependencies, earlier.first))
      depends_on= earlier.first;
  auto &transaction= m_undecided[++m_last_ticket];
  transaction.dependencies= std::move(dependencies);
  transaction.depends_on= depends_on;
  return m_last_ticket;
}

void CommitOrder::end(uint64_t ticket, bool committed)
{
  {
    std::lock_guard<std::mutex> guard(m_mutex);
    m_committing= false;
    m_committing_context= nullptr;
    if (committed)
      m_undecided[ticket].committing= false;
    else
    {
      m_undecided.erase(ticket);
      wake_next();
    }
  }
  m_may_begin.notify_one();
  if (!committed)
    m_changed.notify_all();
}

uint64_t CommitOrder::visible_ticket()
{
  std::lock_guard<std::mutex> guard(m_mutex);
  return m_last_ticket;
}

bool CommitOrder::has_turn(const Undecided::value_type &transaction) const
{
  for (const auto &earlier : m_undecided)
  {
    if (earlier.first >= transaction.first)
      break;
    if (earlier.first <= transaction.second.depends_on || !earlier.second.queued)
      return false;
  }
  return true;
}

/** Only the first that is not queued can have its turn */
void CommitOrder::wake_next()
{
  for (const auto &transaction : m_undecided)
    if (!transaction.second.queued)
    {
      if (transaction.second.waits && has_turn(transaction))
        transaction.second.waits->notify_one();
      return;
    }
}

void CommitOrder::wait_for_turn(uint64_t ticket, bool all_decided)
{
  std::condition_variable turn;
  std::unique_lock<std::mutex> lock(m_mutex);
  auto &transaction= *m_undecided.find(ticket);
  if (all_decided)
    transaction.second.depends_on= ticket;
  transaction.second.waits= &turn;
  turn.wait(lock, [&] { return has_turn(transaction); });
  transaction.second.waits= nullptr;
}

void CommitOrder::queued(uint64_t ticket)
{
  std::lock_guard<std::mutex> guard(m_mutex);
  auto found= m_undecided.find(ticket);
  if (found != m_undecided.end())
    found->second.queued= true;
  wake_next();
}

void CommitOrder::decided(uint64_t ticket)
{
  {
    std::lock_guard<std::mutex> guard(m_mutex);
    m_undecided.erase(ticket);
    wake_next();
  }
  m_changed.notify_all();
}

bool CommitOrder::has_unsaved_decisions()
{
  uint64_t ticket;
  {
    std::lock_guard<std::mutex> guard(m_mutex);
    ticket= all_decided_up_to();
  }
  std::lock_guard<std::mutex> guard(m_file_mutex);
  return m_file && m_file->decided() < ticket;
}

uint64_t CommitOrder::all_decided_up_to() const
{
  return m_undecided.empty() ? m_last_ticket : m_undecided.begin()->first - 1;
}

uint64_t CommitOrder::undecided_before(uint64_t ticket)
{
  std::lock_guard<std::mutex> guard(m_mutex);
  return ticket - 1 - std::min(ticket - 1, all_decided_up_to());
}

bool CommitOrder::store(uint64_t ticket)
{
  std::lock_guard<std::mutex> guard(m_file_mutex);
  return m_file && m_file->decided() < ticket && m_file->store_decided(ticket);
}

bool CommitOrder::store_decided(uint64_t ticket)
{
  {
    std::unique_lock<std::mutex> lock(m_mutex);
    m_changed.wait(lock, [&] { return all_decided_up_to() >= ticket; });
    /* Saves a write to others that wait here */
    ticket= all_decided_up_to();
  }
  return store(ticket);
}

bool CommitOrder::store_all_decided()
{
  uint64_t ticket;
  {
    std::lock_guard<std::mutex> guard(m_mutex);
    ticket= all_decided_up_to();
  }
  return store(ticket);
}

bool CommitOrder::is_stored(uint64_t ticket)
{
  std::lock_guard<std::mutex> guard(m_file_mutex);
  return !m_file || m_file->decided() >= ticket;
}

bool CommitOrder::committed(duckdb::ClientContext &context)
{
  uint64_t before;
  {
    std::unique_lock<std::mutex> lock(m_mutex);
    if (m_committing_context == &context)
      return true;
    before= m_last_ticket;
    m_changed.wait(lock, [&] {
      return m_undecided.empty() || m_undecided.begin()->first > before;
    });
  }
  store(before);
  return false;
}

bool CommitOrder::close()
{
  std::lock_guard<std::mutex> guard(m_mutex);
  m_closed++;
  return m_undecided.empty();
}

bool CommitOrder::wait_until_decided(std::chrono::milliseconds limit)
{
  std::unique_lock<std::mutex> lock(m_mutex);
  return m_changed.wait_for(lock, limit, [&] { return m_undecided.empty(); });
}

void CommitOrder::open()
{
  {
    std::lock_guard<std::mutex> guard(m_mutex);
    m_closed--;
  }
  m_may_begin.notify_all();
}

void CommitOrder::run_checkpoint(const std::function<void()> &checkpoint)
{
  std::lock_guard<std::mutex> one_at_a_time(m_checkpoint_mutex);
  auto &storage= main_database->GetStorageManager();
  struct Opener
  {
    CommitOrder &order;
    ~Opener()
    {
      {
        std::lock_guard<std::mutex> guard(order.m_mutex);
        order.m_new_log= nullptr;
      }
      order.open();
    }
  };
  close();
  Opener opener{*this};
  while (!wait_until_decided(std::chrono::hours(1)))
    ;
  {
    std::lock_guard<std::mutex> guard(m_mutex);
    m_new_log= [&storage] {
      auto lock= storage.GetWALLock();
      auto log= storage.GetWAL();
      return log && log->GetPath() == storage.GetCheckpointWALPath();
    };
  }
  m_may_begin.notify_all();
  checkpoint();
}

/* ----- The marker in DuckDB's log ----- */

/*
  The first number of the marker has the ticket, which must grow, the two flags of
  TransactionKind, and how many transactions before this one are undecided, at most
  as many as the bits can say.
*/
static const uint UNDECIDED_BITS= 16, IN_LOG_BIT= 16, HAS_OTHERS_BIT= 17,
                  TICKET_BIT= 18;

static duckdb::QualifiedName marker_name()
{
  return duckdb::QualifiedName(duckdb::Identifier::InvalidCatalog(),
                               duckdb::Identifier("main"),
                               duckdb::Identifier(MARKER));
}

void create_commit_marker(duckdb::Connection &con)
{
  auto &context= *con.context;
  context.RunFunctionInTransaction([&]() {
    main_database=
        duckdb::DatabaseManager::Get(context)
            .GetDatabase(context,
                         duckdb::DatabaseManager::GetDefaultDatabase(context))
            .get();
  });
  auto result= con.Query("CREATE SEQUENCE IF NOT EXISTS main." +
                         std::string(MARKER));
  if (result->HasError())
    result->ThrowError();
}

void mark_transaction(duckdb::Connection &con, uint64_t ticket, uint64_t xid,
                      TransactionKind kind)
{
  auto &context= *con.context;
  context.RunFunctionInTransaction([&]() {
    auto &sequence= duckdb::Catalog::GetEntry<duckdb::SequenceCatalogEntry>(
        context, marker_name());
    const uint64_t undecided= std::min<uint64_t>(
        commit_order.undecided_before(ticket), (1U << UNDECIDED_BITS) - 1);
    auto data= sequence.GetData();
    data.usage_count= ticket << TICKET_BIT |
                      (uint64_t) kind.has_others << HAS_OTHERS_BIT |
                      (uint64_t) kind.in_log << IN_LOG_BIT | undecided;
    data.counter= (int64_t) xid;
    data.last_value= duckdb::nullopt;
    duckdb::DuckTransaction::Get(context, sequence.ParentCatalog())
        .PushSequenceUsage(sequence, data);
  });
}

void fix_snapshot(duckdb::Connection &con)
{
  auto &context= *con.context;
  context.RunFunctionInTransaction(
      [&]() { duckdb::Transaction::Get(context, *main_database); });
}

bool has_changes(duckdb::Connection &con)
{
  auto &context= *con.context;
  if (!context.transaction.HasActiveTransaction())
    return false;
  bool changes= false;
  context.RunFunctionInTransaction([&]() {
    auto transaction=
        duckdb::MetaTransaction::Get(context).TryGetTransaction(*main_database);
    changes= transaction &&
             transaction->Cast<duckdb::DuckTransaction>().ChangesMade();
  });
  return changes;
}

class CommitWatcher : public duckdb::ClientContextState
{
public:
  void TransactionCommit(duckdb::MetaTransaction &transaction,
                         duckdb::ClientContext &context) override
  {
    /* DuckDB may have freed the transaction of the database by now */
    if (!main_database || transaction.ModifiedDatabase().get() != main_database)
      return;
    automatic_checkpoints.committed(
        commit_order.committed(context));
  }
};

class WatchConnections : public duckdb::ExtensionCallback
{
public:
  void OnConnectionOpened(duckdb::ClientContext &context) override
  {
    context.registered_state->GetOrCreate<CommitWatcher>("mdb_commit_watcher");
  }
};

void watch_commits(duckdb::DatabaseInstance &db)
{
  duckdb::ExtensionCallback::Register(
      duckdb::DBConfig::GetConfig(db),
      duckdb::make_shared_ptr<WatchConnections>());
}

/* ----- Automatic checkpoints ----- */

static bool log_is_long()
{
  return main_database->GetStorageManager().GetWALSize() > checkpoint_threshold;
}

void AutomaticCheckpoints::start()
{
  m_stop= false;
  m_needed= log_is_long();
  m_thread= std::thread([this] { run(); });
}

void AutomaticCheckpoints::stop()
{
  {
    std::lock_guard<std::mutex> guard(m_mutex);
    m_stop= true;
  }
  m_changed.notify_all();
  if (m_thread.joinable())
    m_thread.join();
}

void AutomaticCheckpoints::committed(bool has_ticket)
{
  const bool needed= log_is_long();
  {
    std::lock_guard<std::mutex> guard(m_mutex);
    if ((m_needed || !needed) && (m_unsaved || !has_ticket))
      return;
    m_needed|= needed;
    m_unsaved|= has_ticket;
  }
  m_changed.notify_all();
}

/**
  The binary log or InnoDB must not be asked about a transaction for ever: they
  forget it, or can be replaced.
*/
void AutomaticCheckpoints::save_decisions()
{
  using Clock= std::chrono::steady_clock;
  static constexpr std::chrono::seconds PAUSE{1};
  if (Clock::now() < m_next_save)
    return;
  m_next_save= Clock::now() + PAUSE;
  commit_order.store_all_decided();
}

void AutomaticCheckpoints::confirm_when_saved(void *cookie)
{
  const uint64_t ticket= commit_order.visible_ticket();
  commit_order.store_all_decided();
  if (commit_order.is_stored(ticket))
  {
    commit_checkpoint_notify_ha(cookie);
    return;
  }
  {
    std::lock_guard<std::mutex> guard(m_mutex);
    m_requests.emplace_back(ticket, cookie);
    m_unsaved= true;
  }
  m_changed.notify_all();
}

/** @return whether other requests are left */
bool AutomaticCheckpoints::confirm_saved()
{
  std::vector<void *> saved;
  bool others;
  {
    std::lock_guard<std::mutex> guard(m_mutex);
    if (m_requests.empty())
      return false;
  }
  commit_order.store_all_decided();
  {
    std::lock_guard<std::mutex> guard(m_mutex);
    auto left= std::stable_partition(
        m_requests.begin(), m_requests.end(),
        [](const auto &request) { return !commit_order.is_stored(request.first); });
    for (auto request= left; request != m_requests.end(); request++)
      saved.push_back(request->second);
    m_requests.erase(left, m_requests.end());
    others= !m_requests.empty();
  }
  for (void *cookie : saved)
    commit_checkpoint_notify_ha(cookie);
  return others;
}

void AutomaticCheckpoints::run()
{
  /* Transactions that write stand in the way of a checkpoint */
  static constexpr std::chrono::milliseconds PAUSE{20};
  my_thread_init();
  {
    auto con= DuckdbManager::CreateConnection();
    std::unique_lock<std::mutex> lock(m_mutex);
    while (con && !m_stop)
    {
      if (!m_needed && !m_unsaved)
      {
        m_changed.wait(lock);
        continue;
      }
      if (m_unsaved)
      {
        lock.unlock();
        const bool requested= confirm_saved();
        save_decisions();
        const bool unsaved= commit_order.has_unsaved_decisions();
        lock.lock();
        m_unsaved= unsaved || !m_requests.empty();
        if (!m_needed)
        {
          if (requested)
            m_changed.wait_for(lock, PAUSE,
                               [this] { return m_stop || m_needed; });
          else if (unsaved)
            m_changed.wait_until(lock, m_next_save,
                                 [this] { return m_stop || m_needed; });
          continue;
        }
      }
      m_needed= false;
      lock.unlock();
      bool done= true;
      try
      {
        done= !log_is_long() || try_checkpoint(*con);
      }
      catch (const std::exception &e)
      {
        sql_print_error("DuckDB: a checkpoint failed: %s",
                        duckdb::ErrorData(e).Message().c_str());
      }
      lock.lock();
      if (!done)
      {
        m_needed= true;
        m_changed.wait_for(lock, PAUSE, [this] { return m_stop; });
      }
    }
  }
  my_thread_end();
}

/* ----- CommitRecovery ----- */

bool CommitRecovery::read_log(const std::string &path, bool &has_checkpoint)
{
  has_checkpoint= false;
  auto fs= duckdb::FileSystem::CreateLocal();
  if (!fs->FileExists(path))
    return false;
  std::vector<Transaction> found;
  uint64_t transaction_start= 0;
  try
  {
    duckdb::BufferedFileReader reader(*fs, path.c_str());
    if (reader.Finished())
      return false;
    {
      duckdb::BinaryDeserializer header(reader);
      header.Begin();
      header.ReadProperty<duckdb::WALType>(100, "wal_type");
      const auto version= header.ReadProperty<duckdb::idx_t>(101, "version");
      header.ReadOptionalList(
          102, "db_identifier",
          [](duckdb::Deserializer::List &list, duckdb::idx_t) {
            list.ReadElement<uint8_t>();
          });
      header.ReadPropertyWithDefault<duckdb::optional_idx>(
          103, "checkpoint_iteration");
      header.End();
      if (version != 2)
        return false;
    }
    transaction_start= reader.CurrentOffset();
    bool marked= false;
    Transaction marker{0, 0, {}, path, 0};
    std::vector<uint8_t> entry;
    while (reader.CurrentOffset() + 2 * sizeof(uint64_t) <= reader.FileSize())
    {
      const auto size= reader.Read<uint64_t>(), checksum= reader.Read<uint64_t>();
      /* As when DuckDB replays the log: the end can be cut off by a crash */
      if (!size || size > reader.FileSize() - reader.CurrentOffset())
        break;
      entry.resize(size);
      reader.ReadData(entry.data(), size);
      if (duckdb::Checksum(entry.data(), size) != checksum)
        break;
      duckdb::MemoryStream stream(entry.data(), size);
      duckdb::BinaryDeserializer deserializer(stream);
      deserializer.Begin();
      const auto type=
          deserializer.ReadProperty<duckdb::WALType>(100, "wal_type");
      if (type == duckdb::WALType::CHECKPOINT)
        has_checkpoint= true;
      else if (type == duckdb::WALType::SEQUENCE_VALUE)
      {
        const auto value= duckdb::WALSequenceValue::Deserialize(deserializer);
        if (value.qualified_name.Name() == duckdb::Identifier(MARKER))
        {
          marked= true;
          marker.ticket= value.usage_count >> TICKET_BIT;
          marker.kind.in_log= value.usage_count >> IN_LOG_BIT & 1;
          marker.kind.has_others= value.usage_count >> HAS_OTHERS_BIT & 1;
          marker.xid= (uint64_t) value.counter;
          marker.start= transaction_start;
          const uint64_t undecided=
              value.usage_count & ((1U << UNDECIDED_BITS) - 1);
          if (undecided < (1U << UNDECIDED_BITS) - 1)
            m_decided= std::max(m_decided, marker.ticket - 1 - undecided);
        }
      }
      else if (type == duckdb::WALType::WAL_FLUSH)
      {
        if (marked)
          found.push_back(marker);
        marked= false;
        transaction_start= reader.CurrentOffset();
      }
    }
  }
  catch (const std::exception &e)
  {
    /* DuckDB decides whether it can open the database */
    sql_print_warning("DuckDB: reading %s for recovery stopped: %s",
                      path.c_str(), duckdb::ErrorData(e).Message().c_str());
  }
  for (const auto &transaction : found)
  {
    m_last_ticket= std::max(m_last_ticket, transaction.ticket);
    /* A checkpoint waits until everything before it is decided */
    if (has_checkpoint)
      m_decided= std::max(m_decided, transaction.ticket);
    m_transactions.push_back(transaction);
  }
  return false;
}

bool CommitRecovery::read(const std::string &database_path)
{
  if (m_file.open(database_path + ".commits"))
    return true;
  m_decided= m_last_ticket= m_file.decided();
  bool has_checkpoint;
  if (read_log(database_path + ".wal", has_checkpoint) ||
      (has_checkpoint &&
       read_log(database_path + ".wal.checkpoint", has_checkpoint)))
    return true;
  auto &all= m_transactions;
  all.erase(std::remove_if(all.begin(), all.end(),
                           [&](const Transaction &transaction) {
                             return transaction.ticket <= m_decided;
                           }),
            all.end());
  return false;
}

std::vector<CommitRecovery::Transaction> CommitRecovery::undecided() const
{
  std::vector<Transaction> found;
  for (const auto &transaction : m_transactions)
    if (!m_file.decisions().count(transaction.ticket))
      found.push_back(transaction);
  return found;
}

bool CommitRecovery::decide(uint64_t xid, bool commit)
{
  for (const auto &transaction : m_transactions)
    if (transaction.xid == xid && !m_file.decisions().count(transaction.ticket))
      return !m_file.add_decision(transaction.ticket, commit);
  return false;
}

bool CommitRecovery::finish()
{
  const auto &decisions= m_file.decisions();
  uint64_t last_committed= 0;
  const Transaction *cut= nullptr;
  for (const auto &transaction : m_transactions)
  {
    const auto decision= decisions.find(transaction.ticket);
    if (decision == decisions.end() || decision->second)
      last_committed= transaction.ticket;
  }
  for (const auto &transaction : m_transactions)
  {
    const auto decision= decisions.find(transaction.ticket);
    if (decision == decisions.end() || decision->second)
      continue;
    if (transaction.ticket < last_committed)
      sql_print_error("DuckDB: transaction %llu was rolled back in the other "
                      "engines, but DuckDB keeps it, because a later one is in "
                      "the binary log",
                      (ulonglong) transaction.xid);
    else if (!cut)
      cut= &transaction;
  }
  if (cut)
  {
    sql_print_information("DuckDB: rolling back transactions from %llu on, "
                          "which are not in the binary log",
                          (ulonglong) cut->xid);
    const int file= ::open(cut->log.c_str(), O_RDWR | O_CLOEXEC);
    const bool failed=
        file < 0 || ftruncate(file, (off_t) cut->start) || fsync(file);
    if (failed)
      sql_print_error("DuckDB: cannot cut %s: %s", cut->log.c_str(),
                      strerror(errno));
    if (file >= 0)
      ::close(file);
    if (failed)
      return true;
  }
  m_transactions.clear();
  return m_file.store_decided(m_last_ticket);
}

} // namespace myduck
