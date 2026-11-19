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
#include "swiss_table.h"

namespace quixote::detail {
// Arrow Hashing32::HashIntImp keeps the high product bits before byte swapping.
inline uint32_t HashNumericGroupKey(int64_t value, bool valid) {
  return valid ? static_cast<uint32_t>(__builtin_bswap64(
                     static_cast<uint64_t>(value) * 11400714785074694791ULL)) : 0;
}

inline uint32_t CombineGroupHashes(uint32_t previous, uint32_t hash) {
  return previous ^ (hash + 0x9e3779b9u + (previous << 6) + (previous >> 2));
}

struct GroupScratch {
  explicit GroupScratch(std::pmr::memory_resource* r) : keys(r), valid(r), hashes(r), ids(r) {}
  std::pmr::vector<int64_t> keys;
  std::pmr::vector<uint8_t> valid;
  std::pmr::vector<uint32_t> hashes;
  std::pmr::vector<uint32_t> ids;
};

// Dense payloads are independent of SwissTable slot order.
// Only the owning execution context mutates this state until final merging.
class GroupState {
 public:
  GroupState(std::pmr::memory_resource*, std::size_t keys, std::span<const Field> aggregates);
  void Map(std::span<const int64_t> keys, std::span<const uint8_t> valid,
           std::span<const uint32_t> hashes, std::span<uint32_t> ids);
  void Merge(const GroupState&, std::size_t begin, std::size_t count);
  void Reset();
  void DropLookup();
  std::size_t size() const { return keys_.size() / key_count_; }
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
  struct Lookup {
    explicit Lookup(std::pmr::memory_resource* resource)
        : table(resource), temp(resource, 8 * SwissTable::kMiniBatchLength) {}
    SwissTable table;
    swiss_util::TempVectorStack temp;
  };

  void MapMinibatch(std::span<const int64_t> keys, std::span<const uint8_t> valid,
                    std::span<const uint32_t> hashes, std::span<uint32_t> ids);
  std::optional<Lookup> lookup_;
  std::pmr::memory_resource* resource_;
  std::size_t key_count_, aggregate_count_;
  std::pmr::vector<int64_t> keys_;
  std::pmr::vector<uint8_t> valid_;
  std::pmr::vector<Accumulator> accumulators_;
  std::pmr::vector<uint32_t> hashes_;
  std::pmr::vector<std::size_t> decimal_indices_;
  std::pmr::vector<DecimalSum> decimal_sums_;
  std::size_t decimal_count_ = 0;
};
}  // namespace quixote::detail
