// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <cstdint>
#include <cstddef>
#include <memory_resource>
#include <span>
#include <vector>

namespace quixote::detail {
// Immutable after publication through the join build gate. Exact signed bounds
// surround an exact bitmap, a folded bitmap or a two-bit blocked Bloom filter.
class RuntimeFilter {
 public:
  RuntimeFilter(int64_t low, int64_t high, size_t rows, size_t max_bytes,
                std::pmr::memory_resource*, bool prefer_exact = false);
  // Ordered probe samples size a streaming build's approximate map.
  // Keys outside the sample can still be inserted and found.
  RuntimeFilter(std::span<const int64_t> probe_sample, size_t rows, size_t max_bytes,
                std::pmr::memory_resource*);
  void Insert(int64_t key);
  void SetPruningKeys(std::span<const int64_t> complete_keys);
  bool MayMatchRange(int64_t first, int64_t last) const;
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
  uint64_t distinct_keys() const { return distinct_; }  // Exact bitmap builds only.
  bool bitmap() const { return dense_ || folded_; }
  unsigned fold_shift() const { return fold_shift_; }
  // Low six bits of the golden-ratio multiplier. Successive segments test
  // different bits in the same word when keys have a common alignment.
  static constexpr uint32_t kFoldStride = 21;
  bool covers(int64_t first, int64_t last) const;
  const int64_t low, high;
  std::span<const uint64_t> words() const { return words_; }
 private:
  RuntimeFilter(int64_t, int64_t, size_t rows, size_t max_bytes, std::pmr::memory_resource*,
                bool prefer_exact, std::span<const int64_t> probe_sample);
  std::pmr::vector<uint64_t> words_;
  std::pmr::vector<int64_t> pruning_keys_;
  uint64_t distinct_ = 0;
  uint8_t fold_shift_ = 0;
  bool dense_ = false, folded_ = false;
};

uint64_t RuntimeMaskAvx2(const RuntimeFilter&, const std::byte*, unsigned, unsigned);
uint64_t RuntimeMaskScalar(const RuntimeFilter&, const std::byte*, unsigned, unsigned);
}  // namespace quixote::detail
