#include <my_global.h>
#include "log.h"
#include "wal_group_sync.h"
#include "duckdb/common/local_file_system.hpp"
#include "duckdb/common/virtual_file_system.hpp"

#include <atomic>
#include <condition_variable>
#include <fcntl.h>
#include <map>
#include <mutex>
#include <string>
#include <unistd.h>

namespace myduck
{

namespace
{

thread_local bool tl_defer= false;
thread_local uint64_t tl_ticket= 0;

std::mutex sync_mutex;
std::condition_variable sync_cv;
std::map<std::string, int> pending_fds;
std::atomic<uint64_t> issued{0};
std::atomic<uint64_t> durable{0};
bool leader_active= false;
std::atomic<uint64_t> group_syncs{0};
std::atomic<uint64_t> group_commits{0};

bool is_wal_path(const std::string &path)
{
  static const std::string wal= ".wal";
  static const std::string ckpt= ".wal.checkpoint";
  auto ends_with= [&path](const std::string &s) {
    return path.size() >= s.size() &&
           path.compare(path.size() - s.size(), s.size(), s) == 0;
  };
  return ends_with(wal) || ends_with(ckpt);
}

void sync_fd_or_die(int fd)
{
  if (::fsync(fd) != 0)
  {
    sql_print_error("DuckDB: fsync of the WAL failed, errno %d", errno);
    abort();
  }
}

void wait_durable(std::unique_lock<std::mutex> &lk, uint64_t ticket)
{
  while (durable.load() < ticket)
  {
    if (leader_active)
    {
      sync_cv.wait(lk);
      continue;
    }
    leader_active= true;
    uint64_t target= issued.load();
    std::map<std::string, int> fds;
    fds.swap(pending_fds);
    lk.unlock();
    for (auto &entry : fds)
    {
      sync_fd_or_die(entry.second);
      ::close(entry.second);
    }
    group_syncs.fetch_add(1, std::memory_order_relaxed);
    lk.lock();
    leader_active= false;
    if (target > durable.load())
      durable.store(target);
    sync_cv.notify_all();
  }
}

void flush_pending()
{
  if (issued.load() == durable.load())
    return;
  std::unique_lock<std::mutex> lk(sync_mutex);
  wait_durable(lk, issued.load());
}

class WalGroupSyncFileSystem : public duckdb::LocalFileSystem
{
public:
  void FileSync(duckdb::FileHandle &handle) override
  {
    if (tl_defer && is_wal_path(handle.GetPath()) && defer(handle.GetPath()))
      return;
    flush_pending();
    duckdb::LocalFileSystem::FileSync(handle);
  }

  void MoveFile(const std::string &source, const std::string &target,
                duckdb::optional_ptr<duckdb::FileOpener> opener) override
  {
    flush_pending();
    duckdb::LocalFileSystem::MoveFile(source, target, opener);
  }

  void RemoveFile(const std::string &filename,
                  duckdb::optional_ptr<duckdb::FileOpener> opener) override
  {
    flush_pending();
    duckdb::LocalFileSystem::RemoveFile(filename, opener);
  }

private:
  bool defer(const std::string &path)
  {
    std::lock_guard<std::mutex> lk(sync_mutex);
    if (!pending_fds.count(path))
    {
      int fd= ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
      if (fd < 0)
        return false;
      pending_fds.emplace(path, fd);
    }
    tl_ticket= issued.fetch_add(1) + 1;
    return true;
  }
};

} // namespace

duckdb::unique_ptr<duckdb::FileSystem> make_wal_group_sync_file_system()
{
  return duckdb::make_uniq<duckdb::VirtualFileSystem>(
      duckdb::make_uniq<WalGroupSyncFileSystem>());
}

WalGroupCommit::WalGroupCommit()
{
  tl_defer= true;
  tl_ticket= 0;
}

WalGroupCommit::~WalGroupCommit()
{
  tl_defer= false;
  uint64_t ticket= tl_ticket;
  tl_ticket= 0;
  if (!ticket)
    return;
  group_commits.fetch_add(1, std::memory_order_relaxed);
  std::unique_lock<std::mutex> lk(sync_mutex);
  wait_durable(lk, ticket);
}

uint64_t wal_group_syncs() { return group_syncs.load(); }

uint64_t wal_group_commits() { return group_commits.load(); }

} // namespace myduck
