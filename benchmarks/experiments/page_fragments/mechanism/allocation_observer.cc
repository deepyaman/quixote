// SPDX-License-Identifier: MIT
#include "allocation_observer.h"
#include "check.h"
#include <algorithm>
#include <mutex>

namespace quixote::detail::parquet_scan {
namespace {
class Observer final : public std::pmr::memory_resource {
 public:
  std::mutex mutex;
  PageAllocStats stats;
 private:
  void* do_allocate(std::size_t bytes, std::size_t alignment) override {
    auto* data = upstream_->allocate(bytes, alignment);
    std::lock_guard lock(mutex);
    ++stats.allocations;
    stats.allocated_bytes += bytes;
    stats.live_bytes += bytes;
    stats.peak_bytes = std::max(stats.peak_bytes, stats.live_bytes);
    return data;
  }
  void do_deallocate(void* data, std::size_t bytes, std::size_t alignment) override {
    {
      std::lock_guard lock(mutex);
      CHECK(stats.live_bytes >= bytes);
      stats.live_bytes -= bytes;
    }
    upstream_->deallocate(data, bytes, alignment);
  }
  bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override {
    return this == &other;
  }
  std::shared_ptr<std::pmr::memory_resource> upstream_ = NewDeleteResource();
};
const auto observer = std::make_shared<Observer>();
}
std::shared_ptr<std::pmr::memory_resource> PageMemoryResource() { return observer; }
PageAllocStats PageAllocations() {
  std::lock_guard lock(observer->mutex);
  return observer->stats;
}
void ResetPageAllocations() {
  std::lock_guard lock(observer->mutex);
  CHECK(observer->stats.live_bytes == 0);
  observer->stats = {};
}
}
