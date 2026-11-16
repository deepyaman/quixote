// SPDX-License-Identifier: Apache-2.0
#include "grouping.h"
#include "quixote/error.h"
#include <algorithm>
#include <limits>

namespace quixote::detail {
GroupState::GroupState(std::pmr::memory_resource* resource, std::size_t keys, std::span<const Field> aggregates)
    : scratch(resource), resource_(resource), key_count_(keys), aggregate_count_(aggregates.size()),
      keys_(resource), valid_(resource), accumulators_(resource), hashes_(resource), slots_(resource),
      decimal_indices_(resource), decimal_sums_(resource) {
  for (const auto& field : aggregates) decimal_count_ += field.type.id() == TypeId::Decimal128;
  if (decimal_count_) {
    decimal_indices_.assign(aggregates.size(), SIZE_MAX);
    std::size_t index = 0;
    for (std::size_t c = 0; c < aggregates.size(); ++c)
      if (aggregates[c].type.id() == TypeId::Decimal128) decimal_indices_[c] = index++;
  }
}

void GroupState::Grow() {
  const auto capacity = slots_.empty() ? 32 : CheckedSize(slots_.size(), 2);
  std::pmr::vector<uint32_t> slots(capacity, resource_);
  for (std::size_t id = 0; id < size(); ++id) {
    auto slot = hashes_[id] & (capacity - 1);
    while (slots[slot]) slot = (slot + 1) & (capacity - 1);
    slots[slot] = static_cast<uint32_t>(id + 1);
  }
  slots_.swap(slots);
}

uint32_t GroupState::Insert(std::span<const int64_t> key, std::span<const uint8_t> valid,
                           uint64_t hash, std::size_t slot) {
  if (size() == std::numeric_limits<uint32_t>::max())
    throw EngineError(ErrorCode::ResourceLimit, "too many groups");
  if ((size() + 1) * 2 > slots_.size()) {
    Grow();
    slot = hash & (slots_.size() - 1);
    while (slots_[slot]) slot = (slot + 1) & (slots_.size() - 1);
  }
  const auto id = static_cast<uint32_t>(size());
  keys_.insert(keys_.end(), key.begin(), key.end());
  valid_.insert(valid_.end(), valid.begin(), valid.end());
  accumulators_.resize(CheckedSize(std::size_t(id) + 1, aggregate_count_));
  if (decimal_count_) decimal_sums_.resize(CheckedSize(std::size_t(id) + 1, decimal_count_));
  hashes_.push_back(hash);
  slots_[slot] = id + 1;
  return id;
}

void GroupState::Merge(const GroupState& other, std::size_t begin, std::size_t count) {
  bool failed = false;
  for (std::size_t i = begin; i < begin + count; ++i) {
    const auto id = FindOrInsert(other.Key(i), other.Valid(i), other.hashes_[i]);
    for (std::size_t c = 0; c < aggregate_count_; ++c) {
      auto& target = accumulators_[std::size_t(id) * aggregate_count_ + c];
      const auto& source = other.accumulators_[i * aggregate_count_ + c];
      target.sum += source.sum;
      if (decimal_count_ && decimal_indices_[c] != SIZE_MAX) {
        failed |= source.count > UINT64_MAX - target.count;
        Decimal(id, c).Merge(other.Decimal(i, c));
      }
      target.count += source.count;
    }
  }
  if (failed) throw EngineError(ErrorCode::Invalid, "decimal sum row count overflow");
}

void GroupState::DropLookup() {
  std::pmr::vector<uint32_t>(resource_).swap(slots_);
  scratch = GroupScratch(resource_);
}

void GroupState::Reset() {
  std::pmr::vector<int64_t>(resource_).swap(keys_);
  std::pmr::vector<uint8_t>(resource_).swap(valid_);
  std::pmr::vector<Accumulator>(resource_).swap(accumulators_);
  std::pmr::vector<DecimalSum>(resource_).swap(decimal_sums_);
  std::pmr::vector<uint64_t>(resource_).swap(hashes_);
  DropLookup();
}
}  // namespace quixote::detail
