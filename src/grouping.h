// Licensed to the Apache Software Foundation (ASF) under one
// or more contributor license agreements.  See the NOTICE file
// distributed with this work for additional information
// regarding copyright ownership.  The ASF licenses this file
// to you under the Apache License, Version 2.0 (the
// "License"); you may not use this file except in compliance
// with the License.  You may obtain a copy of the License at
//
//   http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing,
// software distributed under the License is distributed on an
// "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
// KIND, either express or implied.  See the License for the
// specific language governing permissions and limitations
// under the License.
#pragma once
#include "kernels.h"
#include "group_index.h"
#include <algorithm>

namespace quixote::detail {
// Integer multiply/byte-swap and combine adapted from Arrow Hashing64 at the
// clean pin. Nulls use a distinct hash input; equality still checks validity.
inline uint64_t HashGroupKey(uint64_t previous, int64_t value, bool valid) {
  uint64_t hash = 0x9e3779b97f4a7c15ULL;
  if (valid) {
    const uint64_t x = static_cast<uint64_t>(value) * 11400714785074694791ULL;
    hash = __builtin_bswap64(x);
  }
  return previous ^ (hash + 0x9e3779b9UL + (previous << 6) + (previous >> 2));
}

struct GroupScratch {
  explicit GroupScratch(std::pmr::memory_resource* r) : keys(r), valid(r), hashes(r), ids(r) {}
  std::pmr::vector<int64_t> keys;
  std::pmr::vector<uint8_t> valid;
  std::pmr::vector<uint64_t> hashes;
  std::pmr::vector<uint32_t> ids;
};

// No ownership per group: the fingerprint index maps to dense payload IDs.
// Only the owning execution context mutates this state until final merging.
class GroupState {
 public:
  GroupState(std::pmr::memory_resource*, std::size_t keys, std::span<const Field> aggregates);
  uint32_t FindOne(int64_t value, uint8_t valid) {
    const auto hash = HashGroupKey(0, value, valid);
    const auto entry = index_.HomeEntry(hash);
    if (entry && keys_[entry - 1] == value && valid_[entry - 1] == valid) return entry - 1;
    return FindOrInsertSlow({&value, 1}, {&valid, 1}, hash);
  }
  uint32_t FindOrInsert(std::span<const int64_t> key, std::span<const uint8_t> valid, uint64_t hash) {
    const auto entry = index_.HomeEntry(hash);
    if (entry && EqualKey(entry - 1, key, valid, hash)) return entry - 1;
    return FindOrInsertSlow(key, valid, hash);
  }
  void Merge(const GroupState&, std::size_t begin, std::size_t count);
  void Reset();
  void DropLookup();
  std::size_t size() const { return hashes_.size(); }
  std::span<const int64_t> Key(std::size_t id) const { return std::span(keys_).subspan(id * key_count_, key_count_); }
  std::span<const uint8_t> Valid(std::size_t id) const { return std::span(valid_).subspan(id * key_count_, key_count_); }
  std::span<Accumulator> accumulators() { return accumulators_; }
  std::span<const Accumulator> accumulators() const { return accumulators_; }
  DecimalSum& Decimal(std::size_t id, std::size_t aggregate) {
    return decimal_sums_[id * decimal_count_ + decimal_indices_[aggregate]];
  }
  const DecimalSum& Decimal(std::size_t id, std::size_t aggregate) const {
    return decimal_sums_[id * decimal_count_ + decimal_indices_[aggregate]];
  }
  GroupScratch scratch;
 private:
  bool EqualKey(uint32_t id, std::span<const int64_t> key, std::span<const uint8_t> valid,
                uint64_t hash) const {
    if (hashes_[id] != hash) return false;
    if (key_count_ == 1) return keys_[id] == key[0] && valid_[id] == valid[0];
    return std::equal(key.begin(), key.end(), Key(id).begin()) &&
        std::equal(valid.begin(), valid.end(), Valid(id).begin());
  }
  uint32_t FindOrInsertSlow(std::span<const int64_t>, std::span<const uint8_t>, uint64_t hash);
  uint32_t Insert(std::span<const int64_t>, std::span<const uint8_t>, uint64_t hash, std::size_t slot);
  std::pmr::memory_resource* resource_;
  std::size_t key_count_, aggregate_count_;
  std::pmr::vector<int64_t> keys_;
  std::pmr::vector<uint8_t> valid_;
  std::pmr::vector<Accumulator> accumulators_;
  std::pmr::vector<uint64_t> hashes_;
  GroupIndex index_;
  std::pmr::vector<std::size_t> decimal_indices_;
  std::pmr::vector<DecimalSum> decimal_sums_;
  std::size_t decimal_count_ = 0;
};
}  // namespace quixote::detail
