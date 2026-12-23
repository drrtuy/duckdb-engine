#ifndef DUCKDB_KEY_LOCKS_H
#define DUCKDB_KEY_LOCKS_H

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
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

/**
  The primary keys that a transaction has inserted. DuckDB would find a key that
  comes twice only when the batch is written.
*/
class InsertedKeys
{
public:
  /** Later rows are not checked. They take 16 MB. */
  static constexpr size_t MOST= 1000000;

  /** @return whether the key is there already */
  bool add(uint64_t key)
  {
    m_last_is_new= false;
    if (m_count >= MOST)
      return false;
    if ((m_count + 1) * 2 > m_slots.size())
      grow();
    key= key ? key : 1;
    if (!insert(key) && !m_undone.erase(key))
      return true;
    m_last_is_new= true;
    m_of_statement.push_back(key);
    return false;
  }

  /** The row of the last add() was not inserted */
  void undo_last()
  {
    if (!m_last_is_new)
      return;
    m_last_is_new= false;
    m_undone.insert(m_of_statement.back());
    m_of_statement.pop_back();
  }

  void undo_statement()
  {
    m_undone.insert(m_of_statement.begin(), m_of_statement.end());
    end_statement();
  }

  void end_statement()
  {
    m_last_is_new= false;
    m_of_statement.clear();
  }

  /** Rows were deleted or changed: a key that is there can be free again */
  void may_have_lost_rows() { m_is_exact= false; }
  bool is_exact() const { return m_is_exact; }

  void clear() { *this= {}; }

private:
  bool insert(uint64_t key)
  {
    const size_t mask= m_slots.size() - 1;
    size_t slot= key & mask;
    for (; m_slots[slot]; slot= (slot + 1) & mask)
      if (m_slots[slot] == key)
        return false;
    m_slots[slot]= key;
    m_count++;
    return true;
  }

  void grow()
  {
    std::vector<uint64_t> old(std::max<size_t>(m_slots.size() * 2, 64));
    old.swap(m_slots);
    m_count= 0;
    for (const auto key : old)
      if (key)
        insert(key);
  }

  std::vector<uint64_t> m_slots;
  size_t m_count= 0;
  bool m_is_exact= true, m_last_is_new= false;
  std::vector<uint64_t> m_of_statement;
  std::unordered_set<uint64_t> m_undone;
};

} // namespace myduck

#endif
