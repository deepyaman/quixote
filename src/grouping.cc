// SPDX-License-Identifier: Apache-2.0
#include "grouping.h"
#include "group_probe.h"
#include "kernels_ext.h"
#include "vendor/arrow/bit_util.h"
#include "quixote/error.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <limits>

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
namespace {
struct IntegerKeyLanes {
  const std::byte* data;
  const uint8_t* validity;
  uint64_t offset;
  size_t width;

  void Load(size_t first, size_t count, Selection selection, int64_t* keys, uint8_t* valid) const {
    if (!selection && !validity && width == 8) {
      std::memcpy(keys, data + (offset + first) * 8, count * 8);
      std::fill_n(valid, count, 1);
      return;
    }
    for (size_t i = 0; i < count; ++i) {
      const auto row = offset + (selection ? (*selection)[first + i] : first + i);
      valid[i] = !validity || bits::GetBit(validity, row);
      if (!valid[i]) keys[i] = 0;
      else if (width == 8) std::memcpy(keys + i, data + row * 8, 8);
      else {
        int32_t value;
        std::memcpy(&value, data + row * 4, 4);
        keys[i] = value;
      }
    }
  }
};
}  // namespace

bool GroupState::MapFixedKeys(std::span<const Column> input, uint64_t begin, uint64_t count,
                              Selection selection) {
  if (key_count_ > 2) return false;
  std::array<IntegerKeyLanes, 2> lanes;
  for (size_t c = 0; c < key_count_; ++c) {
    const auto& key = *plan.keys[c];
    if (key.op != Op::Column ||
        (key.type != Type::Int32 && key.type != Type::Int64 && key.type != Type::Date32))
      return false;
    const auto& col = input[key.column];
    lanes[c] = {col.values.data(), col.validity.size() ?
        reinterpret_cast<const uint8_t*>(col.validity.data()) : nullptr, begin + col.offset,
        key.type == Type::Int64 ? 8u : 4u};
  }
  constexpr size_t tile = 128;
  int64_t values[2][tile];
  uint8_t valid[2][tile];
  uint32_t hashes[2][tile];
  const size_t rows = selection ? selection->size() : count;
  for (size_t first = 0; first < rows; first += tile) {
    const size_t n = std::min(tile, rows - first);
    for (size_t c = 0; c < key_count_; ++c) {
      lanes[c].Load(first, n, selection, values[c], valid[c]);
      HashGroupKeys(values[c], n, hashes[c]);
    }
    if (key_count_ == 2) {
      for (size_t i = 0; i < n; ++i) {
        const auto a = hashes[0][i];
        hashes[0][i] = a ^ (hashes[1][i] + 0x9e3779b9u + (a << 6) + (a >> 2));
      }
    }
    // Grow() moves slots, but never changes an existing dense payload ID.
    uint32_t candidates[tile]{};
    if (!slots_.empty()) {
      std::copy_n(hashes[0], n, candidates);
      ProbeGroupSlots(slots_.data(), static_cast<uint32_t>(slots_.size() - 1), candidates, n);
    }
    if (key_count_ == 1) {
      for (size_t i = 0; i < n; ++i) {
        const auto id = candidates[i] - 1;
        if (i && values[0][i] == values[0][i - 1] && valid[0][i] == valid[0][i - 1])
          scratch.ids[first + i] = scratch.ids[first + i - 1];
        else if (candidates[i] && keys_[id] == values[0][i] && valid_[id] == valid[0][i])
          scratch.ids[first + i] = id;
        else
          scratch.ids[first + i] = FindOrInsert({values[0] + i, 1}, {valid[0] + i, 1}, hashes[0][i]);
      }
    } else {
      for (size_t i = 0; i < n; ++i) {
        const auto id = candidates[i] - 1;
        const auto offset = size_t(id) * 2;
        if (candidates[i] && keys_[offset] == values[0][i] && keys_[offset + 1] == values[1][i] &&
            valid_[offset] == valid[0][i] && valid_[offset + 1] == valid[1][i]) {
          scratch.ids[first + i] = id;
        } else {
          const int64_t tuple[]{values[0][i], values[1][i]};
          const uint8_t presence[]{valid[0][i], valid[1][i]};
          scratch.ids[first + i] = FindOrInsert(tuple, presence, hashes[0][i]);
        }
      }
    }
  }
  return true;
}

bool GroupState::MapBytePairs(std::span<const Column> input, uint64_t begin, uint64_t count,
                              Selection selection) {
  for (const auto& key : plan.keys)
    if (key->op != Op::Column || key->type != Type::Utf8) return false;
  const auto& a = input[plan.keys[0]->column];
  const auto& b = input[plan.keys[1]->column];
  if (a.validity.size() || b.validity.size()) return false;

  const auto* adata = a.values.data();
  const auto* bdata = b.values.data();
  const auto* aoffsets = a.offsets.data() + 4 * (a.offset + begin);
  const auto* boffsets = b.offsets.data() + 4 * (b.offset + begin);
  struct Entry { unsigned tag; uint32_t id; };
  std::array<Entry, 64> cache{};
  const auto rows = selection ? selection->size() : count;
  for (size_t r = 0; r < rows; ++r) {
    const auto i = selection ? (*selection)[r] : r;
    int32_t ao[2], bo[2];
    std::memcpy(ao, aoffsets + 4 * i, sizeof(ao));
    std::memcpy(bo, boffsets + 4 * i, sizeof(bo));
    if (ao[1] - ao[0] != 1 || bo[1] - bo[0] != 1) return false;
    const auto x = unsigned(adata[ao[0]]), y = unsigned(bdata[bo[0]]);
    const unsigned tag = 1 + (x << 8) + y;
    auto& entry = cache[(x * 31 + y) % cache.size()];
    if (entry.tag != tag) {
      int64_t keys[]{strings.Intern({reinterpret_cast<const char*>(adata + ao[0]), 1}),
                     strings.Intern({reinterpret_cast<const char*>(bdata + bo[0]), 1})};
      constexpr uint8_t valid[]{1, 1};
      const auto hash = HashGroupKey(HashGroupKey(0, keys[0], true), keys[1], true);
      entry = {tag, FindOrInsert(keys, valid, hash)};
    }
    scratch.ids[r] = entry.id;
  }
  return true;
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
#endif

// Decimal SUM and AVG keep exactly the same wide sum and non-null count.
bool GroupState::ReuseDecimalColumn(size_t aggregate) {
  const auto& input = *plan.values[aggregate]->left;
  if (input.op != Op::Column) return false;
  for (size_t c = 0; c < aggregate; ++c) {
    const auto& other = *plan.values[c];
    if ((other.op != Op::Sum && other.op != Op::Avg) ||
        other.left->op != Op::Column || other.left->column != input.column) continue;
    for (size_t group = 0; group < size(); ++group) {
      auto* accum = accumulators_.data() + group * aggregate_count_;
      accum[aggregate] = accum[c];
      Decimal(group, aggregate) = Decimal(group, c);
    }
    return true;
  }
  return false;
}

void GroupState::AddDecimals(size_t aggregate, const Vector& v, std::span<const uint32_t> ids) {
  const auto aggregates = plan.values.size();
  if (v.kind == Vector::Decimal64 && !v.validity) {
    // A block of at most 512 signed 64-bit addends fits exactly in 128 bits.
    std::array<Int128, small_groups> sums{};
    std::array<unsigned, small_groups> counts{};
    const auto* values = v.values + v.offset * 8;
    for (size_t i = 0; i < ids.size(); ++i) {
      int64_t value;
      std::memcpy(&value, values + i * 8, 8);
      sums[ids[i]] += value;
      ++counts[ids[i]];
    }
    for (size_t id = 0; id < size(); ++id) {
      auto& count = accumulators_[id * aggregates + aggregate].count;
      if (counts[id] > UINT64_MAX - count) throw EngineError(ErrorCode::Invalid, "decimal sum row count overflow");
      count += counts[id];
      Decimal(id, aggregate).Add(sums[id]);
    }
    return;
  }
  for (size_t i = 0; i < ids.size(); ++i) {
    if (v.validity && !bits::GetBit(v.validity, v.offset + i)) continue;
    if (!++accumulators_[size_t(ids[i]) * aggregates + aggregate].count)
      throw EngineError(ErrorCode::Invalid, "decimal sum row count overflow");
    Decimal(ids[i], aggregate).Add(ReadLane(v, i));
  }
}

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

void GroupState::Partition(std::size_t begin, std::size_t count, Buckets& buckets) const {
  const bool strings_in_key = std::ranges::any_of(plan.keys,
      [](const auto& key) { return key->type == Type::Utf8; });
  for (size_t i = begin; i < begin + count; ++i) {
    auto hash = static_cast<uint32_t>(hashes_[i]);
    if (strings_in_key) {
      // Context-local intern IDs can differ for the same text.
      hash = 0;
      for (size_t c = 0; c < key_count_; ++c) {
        const auto key = Key(i)[c];
        const uint32_t part = plan.keys[c]->type == Type::Utf8 && Valid(i)[c]
            ? static_cast<uint32_t>(std::hash<std::string_view>{}(strings.Get(key)))
            : HashNumericGroupKey(key, Valid(i)[c]);
        hash ^= part + 0x9e3779b9u + (hash << 6) + (hash >> 2);
      }
    } else if (key_count_ == 1) {
      // Keep nearby integer keys together for ordered inputs such as lineitem.
      hash = HashNumericGroupKey(Key(i)[0] >> 8, true);
    }
    buckets[hash % buckets.size()].push_back(static_cast<uint32_t>(i));
  }
}

void GroupState::Merge(const GroupState& other, std::size_t begin, std::size_t count,
                       std::span<const uint32_t> selected) {
  if (!count) return;
  const bool remap = std::any_of(plan.keys.begin(), plan.keys.end(),
                                 [](const auto& key) { return key->type == Type::Utf8; });
#if defined(QUIXOTE_EXPERIMENTAL_ACERO_GROUPING)
  scratch.ids.resize(count);
  for (std::size_t offset = 0; offset < count;) {
    const auto n = std::min<std::size_t>(SwissTable::kMiniBatchLength, count - offset);
    const auto first = begin + offset;
    auto valid = std::span(other.valid_).subspan(first * key_count_, n * key_count_);
    auto keys = std::span(other.keys_).subspan(first * key_count_, n * key_count_);
    auto hashes = std::span(other.hashes_).subspan(first, n);
    if (!selected.empty()) {
      scratch.keys.resize(n * key_count_);
      scratch.valid.resize(n * key_count_);
      scratch.hashes.resize(n);
      for (size_t r = 0; r < n; ++r) {
        const auto id = selected[offset + r];
        std::ranges::copy(other.Key(id), scratch.keys.begin() + r * key_count_);
        std::ranges::copy(other.Valid(id), scratch.valid.begin() + r * key_count_);
        scratch.hashes[r] = other.hashes_[id];
      }
      keys = scratch.keys;
      valid = scratch.valid;
      hashes = scratch.hashes;
    }
    if (remap) {
      if (selected.empty()) scratch.keys.assign(keys.begin(), keys.end());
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
  for (std::size_t row = 0; row < count; ++row) {
    const size_t i = selected.empty() ? begin + row : selected[row];
#if defined(QUIXOTE_EXPERIMENTAL_ACERO_GROUPING)
    const auto id = scratch.ids[row];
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
