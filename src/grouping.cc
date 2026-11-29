// SPDX-License-Identifier: Apache-2.0
#include "grouping.h"
#include "kernels_ext.h"
#include "quixote/error.h"
#include <algorithm>
#if defined(QUIXOTE_EXPERIMENTAL_ACERO_GROUPING)
#include <array>
#else
#include <limits>
#endif

namespace quixote::detail {
GroupState::GroupState(std::pmr::memory_resource* resource, const BoundPlan& plan)
    : scratch(resource),
      strings(resource),
      extrema(resource),
      plan(plan),
      resource_(resource),
      key_count_(plan.keys.size()),
      aggregate_count_(plan.values.size()),
      keys_(resource),
      valid_(resource),
      accumulators_(resource),
      hashes_(resource),
#if !defined(QUIXOTE_EXPERIMENTAL_ACERO_GROUPING)
      slots_(resource),
#endif
      decimal_indices_(resource),
      decimal_sums_(resource) {
  const auto& aggregates = plan.values;
  for (const auto& expr : aggregates) decimal_count_ += WideAggregate(*expr);
  if (decimal_count_) {
    decimal_indices_.assign(aggregates.size(), SIZE_MAX);
    std::size_t index = 0;
    for (std::size_t c = 0; c < aggregates.size(); ++c)
      if (WideAggregate(*aggregates[c])) decimal_indices_[c] = index++;
  }
}

#if defined(QUIXOTE_EXPERIMENTAL_ACERO_GROUPING)
void GroupState::Map(std::span<const int64_t> keys, std::span<const uint8_t> valid,
                     std::span<const uint32_t> hashes, std::span<uint32_t> ids) {
  if (hashes.empty()) return;
  if (!lookup_) lookup_.emplace(resource_);
  for (std::size_t begin = 0; begin < hashes.size();) {
    const auto count = std::min<std::size_t>(SwissTable::kMiniBatchLength, hashes.size() - begin);
    MapMinibatch(keys.subspan(begin * key_count_, count * key_count_),
                 valid.subspan(begin * key_count_, count * key_count_),
                 hashes.subspan(begin, count), ids.subspan(begin, count));
    begin += count;
  }
}

void GroupState::MapMinibatch(std::span<const int64_t> keys, std::span<const uint8_t> valid,
                              std::span<const uint32_t> hashes, std::span<uint32_t> ids) {
  struct Input {
    GroupState& groups;
    std::span<const int64_t> keys;
    std::span<const uint8_t> valid;
    std::span<const uint32_t> hashes;
  } input{*this, keys, valid, hashes};
  static const SwissTable::EqualImpl equal = [](int count, const uint16_t* selected,
      const uint32_t* ids, uint32_t* mismatches, uint16_t* output, void* context) {
    const auto& in = *static_cast<const Input*>(context);
    const auto& groups = in.groups;
    const auto width = groups.key_count_;
    const auto* stored_keys = groups.keys_.data();
    const auto* stored_valid = groups.valid_.data();
    const auto* keys = in.keys.data();
    const auto* valid = in.valid.data();
    uint32_t out = 0;
    auto compare = [&]<bool Selected>(auto matches) {
      for (int i = 0; i < count; ++i) {
        const auto row = Selected ? selected[i] : i;
        if (!matches(row, ids[row])) output[out++] = row;
      }
    };
    auto compare_rows = [&](auto matches) {
      if (selected) compare.template operator()<true>(matches);
      else compare.template operator()<false>(matches);
    };
    if (width == 1) {
      compare_rows([&](int row, uint32_t id) {
        return stored_keys[id] == keys[row] && stored_valid[id] == valid[row];
      });
    } else {
      compare_rows([&](int row, uint32_t id) {
        const auto key = keys + row * width;
        const auto validity = valid + row * width;
        const auto offset = id * width;
        return std::equal(key, key + width, stored_keys + offset) &&
               std::equal(validity, validity + width, stored_valid + offset);
      });
    }
    *mismatches = out;
  };
  static const SwissTable::AppendImpl append = [](int count, const uint16_t* selected, void* context) {
    if (!count) return;
    const auto& in = *static_cast<const Input*>(context);
    auto& groups = in.groups;
    const auto width = groups.key_count_;
    for (int i = 0; i < count; ++i) {
      const auto row = selected[i];
      const auto key = in.keys.subspan(row * width, width);
      const auto valid = in.valid.subspan(row * width, width);
      groups.keys_.insert(groups.keys_.end(), key.begin(), key.end());
      groups.valid_.insert(groups.valid_.end(), valid.begin(), valid.end());
      groups.hashes_.push_back(in.hashes[row]);
    }
    const auto size = groups.hashes_.size();
    groups.accumulators_.resize(CheckedSize(size, groups.aggregate_count_));
    if (groups.decimal_count_)
      groups.decimal_sums_.resize(CheckedSize(size, groups.decimal_count_));
  };

  std::array<uint8_t, SwissTable::kMiniBatchLength / 8> matches;
  std::array<uint8_t, SwissTable::kMiniBatchLength> slots;
  auto& table = lookup_->table;
  auto& temp = lookup_->temp;
  const auto count = static_cast<int>(hashes.size());
  std::array<uint16_t, SwissTable::kMiniBatchLength> missing;
  int num_missing;
  if (key_count_ == 1) {
    num_missing = table.find_one_batch(count, hashes.data(), keys.data(), valid.data(),
        keys_.data(), valid_.data(), ids.data(), missing.data());
  } else {
    table.early_filter(count, hashes.data(), matches.data(), slots.data());
    table.find(count, hashes.data(), matches.data(), slots.data(), ids.data(), &temp, equal, &input);
    swiss_util::bit_util::bits_to_indexes(0, count, matches.data(), &num_missing, missing.data());
  }
  if (!num_missing) return;
  table.map_new_keys(num_missing, missing.data(), hashes.data(), ids.data(), &temp, equal, append,
                     &input);
}
#else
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
#endif

GroupHash GroupState::RemapStrings(std::span<int64_t> key, std::span<const uint8_t> valid,
                                   const StringPool& source) {
  GroupHash hash = 0;
  for (std::size_t c = 0; c < key_count_; ++c) {
    if (valid[c] && plan.keys[c]->type == Type::Utf8) key[c] = strings.Intern(source.Get(key[c]));
#if defined(QUIXOTE_EXPERIMENTAL_ACERO_GROUPING)
    const auto part = HashNumericGroupKey(key[c], valid[c]);
    hash = c == 0 ? part : CombineGroupHashes(hash, part);
#else
    hash = HashGroupKey(hash, key[c], valid[c]);
#endif
  }
  return hash;
}

void GroupState::Merge(const GroupState& other, std::size_t begin, std::size_t count) {
  if (!count) return;
  const bool remap = std::any_of(plan.keys.begin(), plan.keys.end(),
                                 [](const auto& key) { return key->type == Type::Utf8; });
#if defined(QUIXOTE_EXPERIMENTAL_ACERO_GROUPING)
  scratch.ids.resize(count);
  for (std::size_t offset = 0; offset < count;) {
    const auto n = std::min<std::size_t>(SwissTable::kMiniBatchLength, count - offset);
    const auto first = begin + offset;
    const auto valid = std::span(other.valid_).subspan(first * key_count_, n * key_count_);
    auto keys = std::span(other.keys_).subspan(first * key_count_, n * key_count_);
    auto hashes = std::span(other.hashes_).subspan(first, n);
    if (remap) {
      scratch.keys.assign(keys.begin(), keys.end());
      scratch.hashes.resize(n);
      for (std::size_t r = 0; r < n; ++r) {
        scratch.hashes[r] = RemapStrings(std::span(scratch.keys).subspan(r * key_count_, key_count_),
                                         valid.subspan(r * key_count_, key_count_), other.strings);
      }
      keys = scratch.keys;
      hashes = scratch.hashes;
    }
    Map(keys, valid, hashes, std::span(scratch.ids).subspan(offset, n));
    offset += n;
  }
#endif
  bool failed = false;
  for (std::size_t i = begin; i < begin + count; ++i) {
#if defined(QUIXOTE_EXPERIMENTAL_ACERO_GROUPING)
    const auto id = scratch.ids[i - begin];
#else
    auto key = other.Key(i);
    auto valid = other.Valid(i);
    auto hash = other.hashes_[i];
    if (remap) {
      scratch.keys.assign(key.begin(), key.end());
      hash = RemapStrings(scratch.keys, valid, other.strings);
      key = scratch.keys;
    }
    const auto id = FindOrInsert(key, valid, hash);
#endif
    for (std::size_t c = 0; c < aggregate_count_; ++c) {
      auto& target = accumulators_[std::size_t(id) * aggregate_count_ + c];
      const auto& source = other.accumulators_[i * aggregate_count_ + c];
      const auto& expr = *plan.values[c];
      if (ExtendedAggregate(expr)) {
        MergeExtended(expr, target, WideAggregate(expr) ? &Decimal(id, c) : nullptr, extrema, source,
                      WideAggregate(expr) ? &other.Decimal(i, c) : nullptr, other.extrema);
        continue;
      }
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
#if defined(QUIXOTE_EXPERIMENTAL_ACERO_GROUPING)
  lookup_.reset();
  std::pmr::vector<GroupHash>(resource_).swap(hashes_);
#else
  std::pmr::vector<uint32_t>(resource_).swap(slots_);
#endif
  scratch = GroupScratch(resource_);
}

void GroupState::Reset() {
  strings = StringPool(resource_);
  StringExtrema(resource_).swap(extrema);
  std::pmr::vector<int64_t>(resource_).swap(keys_);
  std::pmr::vector<uint8_t>(resource_).swap(valid_);
  std::pmr::vector<Accumulator>(resource_).swap(accumulators_);
  std::pmr::vector<DecimalSum>(resource_).swap(decimal_sums_);
#if !defined(QUIXOTE_EXPERIMENTAL_ACERO_GROUPING)
  std::pmr::vector<GroupHash>(resource_).swap(hashes_);
#endif
  DropLookup();
}
}  // namespace quixote::detail
