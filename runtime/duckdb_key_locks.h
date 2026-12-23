#ifndef DUCKDB_KEY_LOCKS_H
#define DUCKDB_KEY_LOCKS_H

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace myduck
{

class DuckdbThdContext;

/**
  Unique keys, as hash values, that open transactions have inserted. DuckDB does
  not wait for the other transaction: the second one to insert a key fails. So a
  statement such as INSERT ... ON DUPLICATE KEY UPDATE waits here first and then
  reads the row of the other transaction.

  The locks only avoid errors, DuckDB still checks the keys. So they may be
  incomplete: a transaction gets no more than MOST, and one that could cause a
  deadlock does not wait.
*/
class KeyLocks
{
public:
  static constexpr size_t MOST= 10000;

  /**
    Lock all keys or none.
    @return the first key that another transaction has, or null
  */
  const uint64_t *lock(const std::vector<uint64_t> &keys,
                       const DuckdbThdContext *owner,
                       std::vector<uint64_t> &locked)
  {
    std::lock_guard<std::mutex> guard(m_mutex);
    for (const auto &key : keys)
    {
      const auto found= m_owners.find(key);
      if (found != m_owners.end() && found->second != owner)
        return &key;
    }
    for (const auto key : keys)
      if (m_owners.emplace(key, owner).second)
        locked.push_back(key);
    return nullptr;
  }

  void unlock(std::vector<uint64_t> &locked)
  {
    if (locked.empty())
      return;
    {
      std::lock_guard<std::mutex> guard(m_mutex);
      for (const auto key : locked)
        m_owners.erase(key);
    }
    locked.clear();
    m_released.notify_all();
  }

  /** Until the key is free, but not longer than @p limit */
  void wait(uint64_t key, std::chrono::milliseconds limit)
  {
    std::unique_lock<std::mutex> lock(m_mutex);
    m_released.wait_for(lock, limit, [&] { return !m_owners.count(key); });
  }

private:
  std::mutex m_mutex;
  std::condition_variable m_released;
  std::unordered_map<uint64_t, const DuckdbThdContext *> m_owners;
};

inline KeyLocks key_locks;

} // namespace myduck

#endif
