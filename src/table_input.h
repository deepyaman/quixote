// SPDX-License-Identifier: MIT
#pragma once
#include "batch.h"

namespace quixote::detail {
// Finite immutable input retains its original owners instead of cloning BatchData.
// Logical imports preserve per-batch alias and declared-extent accounting.
class TableInputLease {
 public:
  TableInputLease(std::shared_ptr<MemoryLedger> ledger, Table input, BudgetResource* scratch);
  ~TableInputLease();
  TableInputLease(const TableInputLease&) = delete;
  TableInputLease& operator=(const TableInputLease&) = delete;
  const Table& table() const noexcept { return table_; }
 private:
  // Foreign release callbacks may inspect accounting after the final import drops.
  std::shared_ptr<MemoryLedger> ledger_;
  Table table_;
  uint64_t imported_ = 0;
};
}  // namespace quixote::detail
