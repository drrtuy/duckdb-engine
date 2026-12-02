#pragma once

#include "duckdb.hpp"
#include <cstdint>

namespace myduck
{

duckdb::unique_ptr<duckdb::FileSystem> make_wal_group_sync_file_system();

class WalGroupCommit
{
public:
  WalGroupCommit();
  ~WalGroupCommit();
  WalGroupCommit(const WalGroupCommit &)= delete;
  WalGroupCommit &operator=(const WalGroupCommit &)= delete;
};

uint64_t wal_group_syncs();
uint64_t wal_group_commits();

} // namespace myduck
