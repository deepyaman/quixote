// SPDX-License-Identifier: Apache-2.0
#include "group_index.h"
#include "memory.h"
#include "check.h"
#include <iostream>

using namespace quixote;
using namespace quixote::detail;

void CollisionsGrowthAndReuse() {
  auto ledger = std::make_shared<MemoryLedger>();
  auto budget = std::make_shared<QueryBudget>(ledger, 4 << 20);
  BudgetResource resource(budget);
  for (const bool mixed_tags : {false, true}) {
    GroupIndex index(&resource);
    std::vector<uint64_t> hashes;
    // Identical hashes force exact equality, overflow across control groups,
    // and wrap from the final group to the first after growth.
    for (uint32_t id = 0; id < 2000; ++id) {
      const uint64_t hash = mixed_tags ? (uint64_t(id % 128) << 57) | (id % 7) : UINT64_MAX;
      if (index.NeedsGrowth(hashes.size() + 1)) index.Grow(hashes);
      const auto found = index.Find(hash, [id](uint32_t candidate) { return candidate == id; });
      CHECK(found.id == GroupIndex::missing);
      hashes.push_back(hash);
      index.Insert(found.slot, hash, id);
    }
    for (uint32_t id = 2000; id-- > 0;) {
      CHECK(index.Find(hashes[id], [id](uint32_t candidate) { return candidate == id; }).id == id);
    }
    CHECK(index.Find(UINT64_MAX, [](uint32_t) { return false; }).id == GroupIndex::missing);
    index.Reset();
    CHECK(index.NeedsGrowth(1));
    index.Grow({});
    auto found = index.Find(0, [](uint32_t) { return false; });
    index.Insert(found.slot, 0, 0);
    CHECK(index.Find(0, [](uint32_t id) { return id == 0; }).id == 0);
  }
  CHECK(ledger->stats().working_live_bytes == 0);
}

void FailedGrowthKeepsEntries() {
  auto ledger = std::make_shared<MemoryLedger>();
  auto budget = std::make_shared<QueryBudget>(ledger, 256);
  BudgetResource resource(budget);
  {
    GroupIndex index(&resource);
    index.Grow({}); // Replacement controls fit; replacement IDs must fail.
    auto found = index.Find(17, [](uint32_t) { return false; });
    index.Insert(found.slot, 17, 0);
    bool failed = false;
    try { const uint64_t hash = 17; index.Grow({&hash, 1}); }
    catch (const EngineError& error) { failed = error.code() == ErrorCode::ResourceLimit; }
    CHECK(failed);
    CHECK(index.Find(17, [](uint32_t id) { return id == 0; }).id == 0);
  }
  CHECK(ledger->stats().working_live_bytes == 0);
}

int main() {
  try { CollisionsGrowthAndReuse(); FailedGrowthKeepsEntries(); }
  catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
