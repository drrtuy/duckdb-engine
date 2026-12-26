#include <my_global.h>
#include "log.h"

#undef UNKNOWN

#include "duckdb_log_sync.h"

#include "duckdb.hpp"
#include "duckdb/common/serializer/buffered_file_writer.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <sys/stat.h>

#define SYNC_SYMBOL "_ZN6duckdb18BufferedFileWriter4SyncEv"

namespace myduck
{

static thread_local LogSync::Defer *deferred;

void sync_writer(duckdb::BufferedFileWriter *writer) asm("__real_" SYNC_SYMBOL);
void sync_or_defer(duckdb::BufferedFileWriter *writer) asm("__wrap_" SYNC_SYMBOL);

void sync_or_defer(duckdb::BufferedFileWriter *writer)
{
  log_sync.sync(*writer);
}

LogSync::Defer::Defer() { deferred= this; }
LogSync::Defer::~Defer() { deferred= nullptr; }

/** @return true on error */
static bool find_id(const std::string &path, LogSync::FileId &id)
{
  struct stat status;
  if (stat(path.c_str(), &status))
    return true;
  id= {status.st_dev, status.st_ino};
  return false;
}

void LogSync::sync(duckdb::BufferedFileWriter &log)
{
  if (deferred)
  {
    log.Flush();
    /* DuckDB renames the log and creates new ones with the same name */
    FileId id;
    if (find_id(log.path, id))
      throw duckdb::IOException("Could not find file \"%s\": %s", log.path,
                                strerror(errno));
    std::lock_guard<std::mutex> guard(m_mutex);
    if (!m_file || m_file_id != id)
    {
      /* DuckDB can close its own handle before the sync */
      m_file= log.fs.OpenFile(log.path, duckdb::FileFlags::FILE_FLAGS_WRITE);
      m_file_id= id;
    }
    deferred->m_number= ++m_written;
    return;
  }
  sync_writer(&log);
  FileId id;
  std::lock_guard<std::mutex> guard(m_mutex);
  /* DuckDB writes other files like this, too */
  if (!m_file || find_id(log.path, id) || m_file_id != id)
    return;
  /* The caller holds DuckDB's lock of the log. A checkpoint does this before it
     replaces the log. */
  m_synced= m_written;
  m_file.reset();
}

void LogSync::wait(uint64_t number)
{
  std::unique_lock<std::mutex> lock(m_mutex);
  while (m_synced < number)
  {
    if (m_syncing)
    {
      m_changed.wait(lock);
      continue;
    }
    m_syncing= true;
    const uint64_t written= m_written;
    const auto file= m_file;
    lock.unlock();
    try
    {
      file->Sync();
    }
    catch (const std::exception &e)
    {
      sql_print_error("DuckDB: cannot sync the log: %s. The server stops now.",
                      duckdb::ErrorData(e).Message().c_str());
      fflush(stderr);
      abort();
    }
    lock.lock();
    m_syncing= false;
    m_synced= std::max(m_synced, written);
    m_changed.notify_all();
  }
}

void LogSync::close()
{
  std::lock_guard<std::mutex> guard(m_mutex);
  m_file.reset();
}

} // namespace myduck
