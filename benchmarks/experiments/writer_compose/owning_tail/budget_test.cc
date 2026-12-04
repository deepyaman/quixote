// SPDX-License-Identifier: MIT
#include "memory.h"
#include "check.h"
#include "quixote/error.h"
#include <vector>

using namespace quixote;
using namespace quixote::detail;

int main() {
  auto ledger = std::make_shared<MemoryLedger>();
  auto budget = std::make_shared<QueryBudget>(ledger, 256);
  BudgetResource resource(budget);
  {
    std::pmr::vector<std::byte> existing(&resource);
    existing.resize(32);
    CHECK(budget->RestrictRemaining(32));
    CHECK(ledger->stats().active_reserved_bytes == 64);
    CHECK(budget->state()->limit == 256);
    std::pmr::vector<std::byte> remaining(&resource);
    remaining.resize(32);
    bool under_bound = false, over_budget = false;
    try {
      std::pmr::vector<std::byte> excess(&resource);
      excess.resize(1);
    } catch (const EngineError& error) {
      under_bound = error.code() == ErrorCode::Internal;
    }
    try {
      std::pmr::vector<std::byte> excess(&resource);
      excess.resize(257);
    } catch (const EngineError& error) {
      over_budget = error.code() == ErrorCode::ResourceLimit;
    }
    CHECK(under_bound && over_budget);
    CHECK(!budget->RestrictRemaining(256));
  }
  CHECK(ledger->stats().working_live_bytes == 0);
  budget->Close();
  CHECK(ledger->stats().active_reserved_bytes == 0);
  CHECK(!budget->RestrictRemaining(0));
}
