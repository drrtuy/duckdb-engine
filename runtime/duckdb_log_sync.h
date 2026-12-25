#ifndef DUCKDB_LOG_SYNC_H
#define DUCKDB_LOG_SYNC_H

#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <sys/types.h>
#include <utility>

namespace duckdb
{
class BufferedFileWriter;
class FileHandle;
} // namespace duckdb

namespace myduck
{

/**
  DuckDB syncs its log in each COMMIT, and no other COMMIT can run meanwhile.
  Here one sync serves all transactions that have written to the log by then.
*/
class LogSync
{
public:
  using FileId= std::pair<dev_t, ino_t>;

  /** While it exists, a COMMIT of this thread writes the log without a sync */
  class Defer
  {
  public:
    Defer();
    ~Defer();
    Defer(const Defer &)= delete;
    Defer &operator=(const Defer &)= delete;
    /** What wait() needs, 0 if nothing is left to do */
    uint64_t number() const { return m_number; }

  private:
    friend class LogSync;
    uint64_t m_number= 0;
  };

  /** Until the log is on the disk up to this number. Stops the server if that
      fails, as InnoDB does: others can have seen the changes. */
  void wait(uint64_t number);

  /** Instead of BufferedFileWriter::Sync() */
  void sync(duckdb::BufferedFileWriter &log);

  /** Before DuckDB is closed */
  void close();

private:
  std::mutex m_mutex;
  std::condition_variable m_changed;
  std::shared_ptr<duckdb::FileHandle> m_file;
  FileId m_file_id{};
  uint64_t m_written= 0, m_synced= 0;
  bool m_syncing= false;
};

inline LogSync log_sync;

} // namespace myduck

#endif
