#ifndef DUCKDB_COMMIT_ORDER_H
#define DUCKDB_COMMIT_ORDER_H

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace duckdb
{
class ClientContext;
class Connection;
class DatabaseInstance;
} // namespace duckdb

namespace myduck
{

/**
  A small file next to the database. It says up to which ticket all transactions
  are known to be decided, and what MariaDB decided about others during recovery.
*/
class CommitFile
{
public:
  using Decisions= std::map<uint64_t, bool>;

  /** @return true on error, which is logged */
  bool open(const std::string &path);
  void close();
  ~CommitFile() { close(); }

  /** All transactions up to the ticket are decided; forgets the decisions */
  bool store_decided(uint64_t ticket);
  bool add_decision(uint64_t ticket, bool commit);

  uint64_t decided() const { return m_decided; }
  const Decisions &decisions() const { return m_decisions; }

private:
  std::string m_path;
  int m_file= -1;
  uint64_t m_decided= 0;
  Decisions m_decisions;
};

/**
  DuckDB compares keys with what is committed by now, and not only with what the
  transaction sees. So one can depend on another that it has not seen.
*/
struct KeyUse
{
  /** Rows were deleted or got another key, or do not refer to a parent any more */
  bool frees= false;
  /** Rows were inserted, or deleted, which a child row can prevent */
  bool needs_free= false;
  /** Child rows were inserted */
  bool needs_parent= false;
};

/**
  The rows that a parallel applier has changed, as hash values of their unique keys.
  Other transactions can depend on everything that they see.
*/
class AppliedRows
{
public:
  static constexpr size_t MOST= 10000;

  /** @param applied  whether the statement is a row event of a parallel applier */
  void begin_statement(bool is_first, bool applied);
  void add(const std::vector<uint64_t> &keys);
  /** Such a row can only be told apart from those of other tables */
  void add_without_key(uint64_t table, bool is_new);
  void set_unknown();
  bool are_known() const { return m_known; }
  void sort();
  bool need(const AppliedRows &earlier) const;

private:
  bool m_known= false;
  std::vector<uint64_t> m_changed, m_needed;
};

/** What a transaction can depend on */
struct Dependencies
{
  KeyUse keys{};
  /** Rows were deleted, or got another key, which a child row can prevent */
  bool deletes= false;
  /** Child rows do not refer to their parent any more */
  bool frees_parents= false;
  AppliedRows rows{};
  /** Up to which ticket the transaction can have seen others */
  uint64_t seen= 0;
};

/**
  Transactions that MariaDB commits in two phases. DuckDB commits them in the
  first, in the order of their tickets, and the binary log gets them in the same
  order. So those that DuckDB has and the binary log lacks after a crash are the
  last ones in DuckDB's log, see CommitRecovery.
*/
class CommitOrder
{
public:
  /** Wait for a turn and take the next ticket; COMMIT in DuckDB follows */
  uint64_t begin(duckdb::ClientContext &context, Dependencies dependencies);
  /** The COMMIT has ended. After a failure the ticket is free. */
  void end(uint64_t ticket, bool committed);
  /**
    Until queued() was called for all earlier transactions, and decided() for those
    that this one can depend on, or for all
  */
  void wait_for_turn(uint64_t ticket, bool all_decided);
  /** Up to which ticket DuckDB shows the changes to a new transaction */
  uint64_t visible_ticket();
  /** Later transactions cannot get before this one in MariaDB's log any more */
  void queued(uint64_t ticket);
  void decided(uint64_t ticket);

  /**
    Make sure that recovery does not undo the ticket, for no log names it.
    @return true on error
  */
  bool store_decided(uint64_t ticket);
  /** The same for all transactions that are decided by now */
  bool store_all_decided();
  /** Whether recovery knows of all transactions up to the ticket */
  bool is_stored(uint64_t ticket);

  /**
    A transaction of DuckDB has committed. Without a ticket it must not be undone.
    @return whether it has a ticket
  */
  bool committed(duckdb::ClientContext &context);

  bool has_unsaved_decisions();

  /**
    Keep new transactions out until open().
    @return whether all others are decided already
  */
  bool close();
  void open();
  /** @return false if it takes longer than the limit */
  bool wait_until_decided(std::chrono::milliseconds limit);

  /**
    Run a checkpoint that contains no undecided transaction. Others go on as
    soon as DuckDB has begun a new log for them.
  */
  void run_checkpoint(const std::function<void()> &checkpoint);

  /** What the marker of the ticket says about earlier ones */
  uint64_t undecided_before(uint64_t ticket);

  void start(uint64_t last_ticket, CommitFile *file);

private:
  struct Transaction
  {
    Dependencies dependencies{};
    /** The last one that this one depends on */
    uint64_t depends_on= 0;
    bool committing= true, queued= false;
    /** Set while wait_for_turn() waits */
    std::condition_variable *waits= nullptr;
  };

  using Undecided= std::map<uint64_t, Transaction>;
  bool has_turn(const Undecided::value_type &transaction) const;
  void wake_next();

  uint64_t all_decided_up_to() const;
  bool store(uint64_t ticket);

  std::mutex m_mutex, m_file_mutex, m_checkpoint_mutex;
  /** For begin(), and for those that wait until others are decided */
  std::condition_variable m_may_begin, m_changed;
  Undecided m_undecided;
  uint64_t m_last_ticket= 0;
  uint m_closed= 0;
  bool m_committing= false;
  duckdb::ClientContext *m_committing_context= nullptr;
  std::function<bool()> m_new_log;
  CommitFile *m_file= nullptr;
};

inline CommitOrder commit_order;

/** Who can say after a crash whether a transaction was committed */
struct TransactionKind
{
  /** It has events for the binary log */
  bool in_log= false;
  /** Other engines have prepared it before DuckDB, and commit it before DuckDB */
  bool has_others= false;
};

/** Put the ticket and the transaction number of MariaDB into the open
    transaction. May throw. */
void mark_transaction(duckdb::Connection &con, uint64_t ticket, uint64_t xid,
                      TransactionKind kind);

bool has_changes(duckdb::Connection &con);

/** A transaction sees what is committed at its first use of the database:
    use it now. May throw. */
void fix_snapshot(duckdb::Connection &con);

/** Create what mark_transaction() needs. May throw. */
void create_commit_marker(duckdb::Connection &con);

/** Tells CommitOrder and AutomaticCheckpoints of every COMMIT */
void watch_commits(duckdb::DatabaseInstance &db);

/**
  Runs checkpoints when the log is longer than duckdb_checkpoint_threshold. The
  COMMIT of DuckDB does not, see CommitOrder::run_checkpoint(). It also saves which
  transactions are decided.
*/
class AutomaticCheckpoints
{
public:
  void start();
  void stop();
  /** Called after each COMMIT */
  void committed(bool has_ticket);
  /**
    Tell MariaDB when all transactions that DuckDB has committed by now are saved
    as decided. It need not keep the binary log for them any more then.
  */
  void confirm_when_saved(void *cookie);

private:
  void run();
  void save_decisions();
  bool confirm_saved();

  std::mutex m_mutex;
  std::condition_variable m_changed;
  std::thread m_thread;
  bool m_needed= false, m_unsaved= false, m_stop= false;
  /** What confirm_when_saved() was asked for, with the last ticket */
  std::vector<std::pair<uint64_t, void *>> m_requests;
  std::chrono::steady_clock::time_point m_next_save{};
};

inline AutomaticCheckpoints automatic_checkpoints;

/** What a crash left undecided at the end of DuckDB's log */
class CommitRecovery
{
public:
  /**
    Read the log of a database that is not open yet.
    @return true on error, which is logged
  */
  bool read(const std::string &database_path);

  struct Transaction
  {
    uint64_t ticket;
    uint64_t xid;
    TransactionKind kind;
    /** The file and where the transaction starts in it */
    std::string log;
    uint64_t start;
  };

  /** Transactions without a decision */
  std::vector<Transaction> undecided() const;
  /** @return false if there is no such transaction */
  bool decide(uint64_t xid, bool commit);

  /**
    Cut off what MariaDB has rolled back; DuckDB can open the database then.
    @return true on error, which is logged
  */
  bool finish();

  uint64_t last_ticket() const { return m_last_ticket; }
  CommitFile &file() { return m_file; }

private:
  bool read_log(const std::string &path, bool &has_checkpoint);

  CommitFile m_file;
  std::vector<Transaction> m_transactions;
  uint64_t m_last_ticket= 0, m_decided= 0;
};

} // namespace myduck

#endif
