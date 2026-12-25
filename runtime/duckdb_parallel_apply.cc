#include "duckdb_parallel_apply.h"

#include <algorithm>

namespace myduck
{

static bool has_any(const RowKeys &taken, const std::vector<uint64_t> &keys)
{
  return !taken.empty() &&
         std::any_of(keys.begin(), keys.end(),
                     [&](uint64_t key) { return taken.count(key); });
}

void ParallelApply::begin(Owner owner, THD *thd, const Position &position)
{
  std::lock_guard<std::mutex> guard(m_mutex);
  auto &transaction= m_open[owner];
  transaction= Transaction();
  transaction.thd= thd;
  transaction.position= position;
  transaction.seen= m_count;
}

void ParallelApply::set_unknown(Owner owner)
{
  std::lock_guard<std::mutex> guard(m_mutex);
  const auto found= m_open.find(owner);
  /* It keeps its keys, for earlier transactions can still look for them */
  if (found != m_open.end())
    found->second.is_known= false;
}

void ParallelApply::end(Owner owner, End how)
{
  std::lock_guard<std::mutex> guard(m_mutex);
  const auto found= m_open.find(owner);
  if (found == m_open.end())
    return;
  Transaction ended= std::move(found->second);
  m_open.erase(found);
  const Position &position= ended.position;
  if (how == End::COMMIT)
    m_last[position.domain]= position;
  if (how != End::ROLLBACK)
    m_committed.push_back({++m_count, position.domain, ended.is_known,
                           std::move(ended.keys)});
  uint64_t seen_by_all= m_count;
  for (const auto &open : m_open)
    seen_by_all= std::min(seen_by_all, open.second.seen);
  while (!m_committed.empty() && m_committed.front().number <= seen_by_all)
    m_committed.pop_front();
  for (const auto *watch : m_watches)
    if (watch->m_domain == position.domain &&
        (!watch->m_id || (how == End::COMMIT && watch->m_id <= position.id)))
      watch->m_wake();
}

ParallelApply::Answer
ParallelApply::claim(Owner owner, const std::vector<uint64_t> &keys,
                     const std::function<void(THD *later)> &restart)
{
  std::lock_guard<std::mutex> guard(m_mutex);
  auto &own= m_open.at(owner);
  for (const auto &earlier : m_committed)
    if (earlier.number > own.seen && earlier.domain == own.position.domain &&
        (!earlier.is_known || has_any(earlier.keys, keys)))
      return Answer::STALE;
  bool is_taken= false;
  for (const auto &open : m_open)
  {
    const Transaction &other= open.second;
    if (open.first == owner || other.position.domain != own.position.domain)
      continue;
    const bool is_earlier= other.position.id < own.position.id;
    if (!(is_earlier && !other.is_known) && !has_any(other.keys, keys))
      continue;
    is_taken= true;
    if (!is_earlier)
      restart(other.thd);
  }
  if (is_taken)
    return Answer::TAKEN;
  if (!own.is_known)
    return Answer::CLAIMED;
  if (own.keys.size() + keys.size() > MOST_KEYS)
    return Answer::FULL;
  own.keys.insert(keys.begin(), keys.end());
  return Answer::CLAIMED;
}

bool ParallelApply::restart_later(
    Owner owner, const std::function<void(THD *later)> &restart)
{
  std::lock_guard<std::mutex> guard(m_mutex);
  const auto &own= m_open.at(owner).position;
  bool found= false;
  for (const auto &open : m_open)
  {
    const auto &other= open.second;
    /* One that is unknown has waited for all earlier ones before its changes */
    if (other.position.domain != own.domain || other.position.id <= own.id ||
        other.keys.empty())
      continue;
    found= true;
    restart(other.thd);
  }
  return found;
}

ParallelApply::Position ParallelApply::last_committed(const void *domain)
{
  std::lock_guard<std::mutex> guard(m_mutex);
  const auto found= m_last.find(domain);
  return found == m_last.end() ? Position() : found->second;
}

ParallelApply::Watch::Watch(ParallelApply &apply, const void *domain,
                            uint64_t id, std::function<void()> wake)
    : m_apply(apply), m_domain(domain), m_id(id), m_wake(std::move(wake))
{
  std::lock_guard<std::mutex> guard(m_apply.m_mutex);
  m_apply.m_watches.push_back(this);
}

ParallelApply::Watch::~Watch()
{
  std::lock_guard<std::mutex> guard(m_apply.m_mutex);
  auto &all= m_apply.m_watches;
  all.erase(std::find(all.begin(), all.end(), this));
}

} // namespace myduck
