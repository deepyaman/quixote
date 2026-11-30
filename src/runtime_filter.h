// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <cstdint>
#include <cstddef>
#include <memory_resource>
#include <span>
#include <vector>

namespace quixote::detail {
// Immutable after publication through the join build gate. Exact signed bounds
// surround either an exact bitmap or a blocked Bloom filter with two bits per key.
class RuntimeFilter {
 public:
  RuntimeFilter(int64_t low, int64_t high, size_t rows, size_t max_bytes,
                std::pmr::memory_resource*, bool ordered_probe = false);
  void Insert(int64_t key);
  bool Contains(int64_t key) const;
  uint64_t Mask(const std::byte* values, unsigned width, unsigned count) const;
  bool empty() const { return low > high; }
  bool sparse_exact() const { return dense_ && distinct_ <= (uint64_t(high) - uint64_t(low)) / 8; }
  void KeepBoundsIfNearlyFull() {
    if (!dense_) return;
    const auto span = uint64_t(high) - uint64_t(low) + 1;
    if (span - distinct_ > span / 8) return;
    std::pmr::vector<uint64_t>(words_.get_allocator()).swap(words_);
    dense_ = false;
  }
  bool same_members(const RuntimeFilter& other) const {
    return dense_ && other.dense_ && low == other.low && high == other.high && words_ == other.words_;
  }
  bool dense() const { return dense_; }
  bool covers(int64_t first, int64_t last) const;
  const int64_t low, high;
  std::span<const uint64_t> words() const { return words_; }
 private:
  std::pmr::vector<uint64_t> words_;
  uint64_t distinct_ = 0;
  bool dense_ = false;
};

uint64_t RuntimeMaskAvx2(const RuntimeFilter&, const std::byte*, unsigned, unsigned);
uint64_t RuntimeMaskScalar(const RuntimeFilter&, const std::byte*, unsigned, unsigned);
}  // namespace quixote::detail
