// SPDX-License-Identifier: MIT
#include "allocation_observer.h"
#include "check.h"
#include <barrier>
#include <thread>
#include <vector>

using namespace quixote::detail;
using namespace quixote::detail::parquet_scan;

int main() {
  ResetPageAllocations();
  auto ledger = std::make_shared<MemoryLedger>();
  auto budget = std::make_shared<QueryBudget>(ledger, 1 << 20);
  {
    auto one = std::move(MutableBuffer::Allocate(budget, 65536, 64, PageMemoryResource())).Freeze();
    auto alias = one.Slice(0, 1);
    auto two = MutableBuffer::Allocate(budget, 65536, 64, PageMemoryResource());
    auto s = PageAllocations();
    CHECK(s.allocations == 2 && s.allocated_bytes == 131072);
    CHECK(s.live_bytes == 131072 && s.peak_bytes == 131072);
    one = {};
    CHECK(PageAllocations().live_bytes == 131072);
    alias = {};
    CHECK(PageAllocations().live_bytes == 65536);
  }
  CHECK(PageAllocations().live_bytes == 0);
  CHECK(PageAllocations().peak_bytes == 131072);
  ResetPageAllocations();
  std::barrier gate(4);
  std::vector<std::thread> threads;
  for (int n = 0; n < 4; ++n) threads.emplace_back([&] {
    auto data = MutableBuffer::Allocate(budget, 65536, 64, PageMemoryResource());
    gate.arrive_and_wait();
  });
  for (auto& thread : threads) thread.join();
  const auto s = PageAllocations();
  CHECK(s.allocations == 4 && s.allocated_bytes == 262144);
  CHECK(s.peak_bytes == 262144 && s.live_bytes == 0);
  CHECK(ledger->stats().working_live_bytes == 0);
}
