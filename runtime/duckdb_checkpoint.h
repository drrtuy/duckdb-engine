#ifndef DUCKDB_CHECKPOINT_H
#define DUCKDB_CHECKPOINT_H

#include <chrono>
#include <functional>

namespace duckdb
{
class Connection;
}

namespace myduck
{

constexpr std::chrono::milliseconds FIRST_CHECKPOINT_TURN{100};
constexpr std::chrono::milliseconds LONGEST_CHECKPOINT_TURN{1000};

void let_checkpoint_go_first(const std::function<bool()> &stop);

class CheckpointTurn
{
public:
  CheckpointTurn();
  ~CheckpointTurn() { end(); }
  void end();
  CheckpointTurn(const CheckpointTurn &)= delete;
  CheckpointTurn &operator=(const CheckpointTurn &)= delete;

private:
  bool m_mine;
};

bool try_checkpoint(duckdb::Connection &con, CheckpointTurn *turn= nullptr);

} // namespace myduck

#endif /* DUCKDB_CHECKPOINT_H */
