// SPDX-License-Identifier: MIT
#pragma once
#include "memory.h"

namespace quixote::detail::parquet_scan {
struct PageAllocStats {
  uint64_t allocations = 0, allocated_bytes = 0, live_bytes = 0, peak_bytes = 0;
};
std::shared_ptr<std::pmr::memory_resource> PageMemoryResource();
PageAllocStats PageAllocations();
void ResetPageAllocations();
}
