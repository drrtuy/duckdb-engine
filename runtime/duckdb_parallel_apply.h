#ifndef DUCKDB_PARALLEL_APPLY_H
#define DUCKDB_PARALLEL_APPLY_H

#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <unordered_set>
#include <vector>

class THD;

namespace myduck
{

/** Unique keys of changed rows, as hash values */
using RowKeys= std::unordered_set<uint64_t>;

/**
  Transactions of the source that parallel appliers have open. An event does not
  notice in DuckDB that an earlier transaction has yet to write its row, and DuckDB
  lets no transaction wait for another. So each one claims the keys of its rows here
  first. It waits for an earlier one that has the same row, and an earlier one makes
  a later one start again.
*/
class ParallelApply
{
public:
  /** One session, as long as its transaction is open */
  using Owner= const void *;

  static constexpr size_t MOST_KEYS= 10000;

  struct Position
  {
    /** Transactions with the same one commit in the order of their ids */
    const void *domain= nullptr;
    uint64_t id= 0;
    uint64_t seq_no= 0;
  };

  /** Before the snapshot of the transaction is taken */
  void begin(Owner owner, THD *thd, const Position &position);
  /** Nobody knows which rows it changes: it conflicts with all later ones */
  void set_unknown(Owner owner);
  enum class End
  {
    ROLLBACK,
    COMMIT,
    /** DDL commits more than once */
    PARTIAL_COMMIT
  };
  void end(Owner owner, End how);

  enum class Answer
  {
    CLAIMED,
    /** The snapshot lacks an earlier transaction with the row */
    STALE,
    /** Another transaction has the row still */
    TAKEN,
    /** There are too many keys. The transaction has to become unknown, but not
        before all earlier ones have ended: they look for its keys. */
    FULL
  };
  /** @param restart  asks the server to roll back a later transaction */
  Answer claim(Owner owner, const std::vector<uint64_t> &keys,
               const std::function<void(THD *later)> &restart);
  /** Let all later ones with claims start again. @return false if there are none */
  bool restart_later(Owner owner,
                     const std::function<void(THD *later)> &restart);

  /** The last one that DuckDB has committed. All before it are committed, too. */
  Position last_committed(const void *domain);

  /** Calls a function when a transaction with this id or a later one has committed,
      or for the id 0 when any has ended */
  class Watch
  {
  public:
    Watch(ParallelApply &apply, const void *domain, uint64_t id,
          std::function<void()> wake);
    ~Watch();
    Watch(const Watch &)= delete;
    Watch &operator=(const Watch &)= delete;

  private:
    friend class ParallelApply;
    ParallelApply &m_apply;
    const void *m_domain;
    uint64_t m_id;
    std::function<void()> m_wake;
  };

private:
  struct Transaction
  {
    THD *thd= nullptr;
    Position position;
    /** What was committed when the snapshot was taken, see Committed::number */
    uint64_t seen= 0;
    bool is_known= true;
    RowKeys keys;
  };
  struct Committed
  {
    uint64_t number;
    const void *domain;
    bool is_known;
    RowKeys keys;
  };

  std::mutex m_mutex;
  std::map<Owner, Transaction> m_open;
  /** Those that a snapshot of an open one can lack */
  std::deque<Committed> m_committed;
  std::map<const void *, Position> m_last;
  uint64_t m_count= 0;
  std::vector<Watch *> m_watches;
};

inline ParallelApply parallel_apply;

} // namespace myduck

#endif
