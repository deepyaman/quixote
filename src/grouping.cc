// SPDX-License-Identifier: Apache-2.0
#include "grouping.h"
#include "group_probe.h"
#include "string_ops_view.h"
#include "kernels_ext.h"
#include "vendor/arrow/bit_util.h"
#include "quixote/error.h"
#include <algorithm>
#include <array>
#include <bit>
#include <bitset>
#include <cstring>
#include <limits>

namespace quixote::detail {
GroupState::GroupState(std::pmr::memory_resource* resource, const BoundPlan& plan,
                       std::pmr::memory_resource* key_storage)
    : scratch(resource),
      strings(key_storage, resource),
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
      slots_(resource), distinct_bits_(resource),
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

  template <typename T>
  int64_t Read(size_t row) const {
    T value;
    std::memcpy(&value, data + (offset + row) * sizeof(T), sizeof(T));
    return value;
  }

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

// Work on a small tile of physical columns. A join often repeats a string
// for several adjacent matches; its interned ID is reusable within the tile.
template <size_t N, bool DeferDistinct = false>
bool MapColumnTuple(GroupState& group, std::span<const Column> input, uint64_t begin,
                    uint64_t count, Selection selection) {
  const auto& exprs = group.plan.keys;
  for (const auto& key : exprs) {
    if (key->op != Op::Column || (!key->type.has_byte_offsets() && key->type != Type::Int32 &&
        key->type != Type::Int64 && key->type != Type::Date32)) return false;
  }
  constexpr size_t tile = 64;
  const size_t rows = selection ? selection->size() : count;
  for (size_t first = 0; first < rows; first += tile) {
    const auto n = std::min(rows - first, tile);
    std::array<int64_t, N> keys[tile];
    std::array<uint8_t, N> valid[tile];
    uint64_t hashes[tile]{};
    for (size_t c = 0; c < N; ++c) {
      const auto& column = input[exprs[c]->column];
      const auto type = exprs[c]->type;
      const auto* bitmap = reinterpret_cast<const uint8_t*>(column.validity.data());
      const IntegerKeyLanes lanes{column.values.data(), bitmap, begin + column.offset,
                                  type == Type::Int64 ? 8u : 4u};
      const StringColumnView strings(column);
      StringValue previous;
      int64_t previous_id = 0;
      for (size_t i = 0; i < n; ++i) {
        const auto r = selection ? (*selection)[first + i] : first + i;
        bool present;
        int64_t value = 0;
        if (type.has_byte_offsets()) {
          const auto text = strings.Get(begin + r);
          present = text.has_value();
          if (present) {
            if (text != previous) {
              previous_id = group.strings.Intern(*text);
              previous = text;
            }
            value = previous_id;
          }
        } else {
          present = !column.validity.size() || bits::GetBit(bitmap, lanes.offset + r);
          if (present) value = lanes.width == 8 ? lanes.Read<int64_t>(r) : lanes.Read<int32_t>(r);
        }
        keys[i][c] = value;
        valid[i][c] = present;
        hashes[i] = HashGroupKey(hashes[i], value, present);
      }
    }
    size_t i = 0;
    if constexpr (DeferDistinct) {
      // Probe a sample in every tile so a duplicate-heavy tail returns to
      // local deduplication even when the batch starts with unique keys.
      if (n > 8 && group.size() + n <= 32768) {
        const auto before = group.size();
        for (; i < 8; ++i) group.FindOrInsert(keys[i], valid[i], hashes[i]);
        if (group.size() - before >= 6) {
          group.AppendDistinct(keys + i, valid + i, {hashes + i, n - i});
          continue;
        }
      }
    }
    for (; i < n; ++i) {
      const auto id = group.FindOrInsert(keys[i], valid[i], hashes[i]);
      if constexpr (!DeferDistinct) group.scratch.ids[first + i] = id;
    }
  }
  return true;
}
}  // namespace

// A fused prefix count eliminates duplicate full tuples in the destination
// partition. Where most sampled tuples are new, retain the rest of the tile
// directly, up to one work quantum per source.
bool GroupState::BufferDistinct(std::span<const Column> input, uint64_t begin, uint64_t count,
                                Selection selection) {
  if (key_count_ == 3) return MapColumnTuple<3, true>(*this, input, begin, count, selection);
  if (key_count_ == 4) return MapColumnTuple<4, true>(*this, input, begin, count, selection);
  return false;
}

void GroupState::AppendDistinct(const void* keys, const void* validity, std::span<const uint64_t> hashes) {
  const size_t base = keys_.size();
  const size_t lanes = key_count_ * hashes.size();
  keys_.resize(base + lanes);
  valid_.resize(base + lanes);
  std::memcpy(keys_.data() + base, keys, lanes * sizeof(int64_t));
  std::memcpy(valid_.data() + base, validity, lanes);
  hashes_.insert(hashes_.end(), hashes.begin(), hashes.end());
}

bool GroupState::MapFixedKeys(std::span<const Column> input, uint64_t begin, uint64_t count,
                              Selection selection) {
  if (key_count_ == 3) return MapColumnTuple<3>(*this, input, begin, count, selection);
  if (key_count_ == 4) return MapColumnTuple<4>(*this, input, begin, count, selection);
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
  // Distinct needs no row-to-group IDs. A compact numeric domain can record
  // membership in bits and keep just the first occurrence in the payload.
  if (key_count_ == 1 && !aggregate_count_ && !selection && !lanes[0].validity &&
      count && (size() == 0 || !distinct_bits_.empty())) {
    auto map_distinct = [&]<typename T>() {
      auto low = lanes[0].Read<T>(0), high = low;
      for (size_t i = 1; i < count; ++i) {
        const auto value = lanes[0].Read<T>(i);
        low = std::min(low, value);
        high = std::max(high, value);
      }
      if (distinct_bits_.empty()) {
        const auto base = low & ~int64_t{4095};
        const uint64_t width = uint64_t(high) - uint64_t(base);
        // At most 128 KiB and at most eight bytes per row in the first batch.
        if (width >= std::min<uint64_t>(1 << 20, count * 64)) return false;
        distinct_base_ = base;
        distinct_bits_.resize(std::bit_ceil(width / 64 + 1));
      }
      if (low < distinct_base_ || (uint64_t(high) - uint64_t(distinct_base_)) / 64 >= distinct_bits_.size())
        return false;
      for (size_t i = 0; i < count; ++i) AddDistinct(lanes[0].Read<T>(i));
      valid_.resize(size(), 1);
      return true;
    };
    if (lanes[0].width == 8 ? map_distinct.template operator()<int64_t>()
                            : map_distinct.template operator()<int32_t>()) return true;
  }
  if (!distinct_bits_.empty()) {
    // All earlier keys are already in keys_ and hashes_. Before normal lookups
    // (including nulls), index those keys exactly once.
    Grow();
    std::pmr::vector<uint64_t>(resource_).swap(distinct_bits_);
  }
  // Append a sorted prefix without building a lookup table. A later unsorted
  // batch builds the ordinary index from the retained canonical hashes.
  if (key_count_ == 1 && slots_.empty() && !selection && !lanes[0].validity) {
    auto append_ordered = [&]<typename T>() {
      bool ordered = true;
      for (size_t row = 0; row < count; ++row) {
        const auto value = lanes[0].Read<T>(row);
        if (!keys_.empty() && value < keys_.back()) {
          ordered = false;
          break;
        }
        if (keys_.empty() || value != keys_.back()) {
          if (keys_.size() == UINT32_MAX)
            throw EngineError(ErrorCode::ResourceLimit, "too many groups");
          keys_.push_back(value);
          hashes_.push_back(HashNumericGroupKey(value, true));
        }
        scratch.ids[row] = static_cast<uint32_t>(keys_.size() - 1);
      }
      valid_.resize(size(), 1);
      accumulators_.resize(CheckedSize(size(), aggregate_count_));
      decimal_sums_.resize(CheckedSize(size(), decimal_count_));
      return ordered;
    };
    if (lanes[0].width == 8 ? append_ordered.template operator()<int64_t>()
                            : append_ordered.template operator()<int32_t>()) return true;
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
    if (key->op != Op::Column || !key->type.has_byte_offsets()) return false;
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

// Equal-width lanes keep the prefix in the high bits. Reserve the largest
// lane value for null. Intern IDs must be translated into this partition's
// pool before comparing words from different source contexts.
bool GroupState::PackDistinct(const GroupState& source, std::span<const uint32_t> rows,
                              std::pmr::vector<uint64_t>& tuples) {
  const unsigned bits = 64 / key_count_;
  const uint64_t mask = (uint64_t{1} << bits) - 1;
  std::array<int64_t, 256> translated;
  translated.fill(-1);
  const auto base = tuples.size();
  tuples.resize(base + rows.size());
  for (size_t c = 0; c < key_count_; ++c) {
    const bool text = plan.keys[c]->type.has_byte_offsets();
    for (size_t r = 0; r < rows.size(); ++r) {
      const size_t i = size_t(rows[r]) * key_count_ + c;
      uint64_t lane = mask;
      if (source.valid_[i]) {
        lane = source.keys_[i];
        if (text) {
          if (lane < translated.size()) {
            auto& id = translated[lane];
            if (id < 0) id = strings.Intern(source.strings.Get(lane));
            lane = id;
          } else {
            lane = strings.Intern(source.strings.Get(lane));
          }
        }
        if (lane >= mask) return false;
      }
      tuples[base + r] = (tuples[base + r] << bits) | lane;
    }
  }
  return true;
}

void GroupState::CountPackedPrefixes(std::span<uint64_t> tuples, size_t tuple_width) {
  const unsigned bits = 64 / tuple_width;
  const unsigned suffix_bits = bits * (tuple_width - key_count_);
  const uint64_t mask = (uint64_t{1} << bits) - 1;
  std::sort(tuples.begin(), tuples.end());
  for (size_t i = 0; i < tuples.size();) {
    const auto prefix = tuples[i] >> suffix_bits;
    uint64_t count = 1;
    while (++i < tuples.size() && (tuples[i] >> suffix_bits) == prefix)
      count += tuples[i] != tuples[i - 1];
    // Each run is a new group, and this partition is ready to publish.
    // Append the dense payload directly without constructing a lookup index.
    uint64_t hash = 0;
    for (size_t c = 0; c < key_count_; ++c) {
      const auto lane = (prefix >> (bits * (key_count_ - c - 1))) & mask;
      const bool valid = lane != mask;
      const int64_t key = valid ? static_cast<int64_t>(lane) : 0;
      keys_.push_back(key);
      valid_.push_back(valid);
      hash = HashGroupKey(hash, key, valid);
    }
    hashes_.push_back(hash);
    accumulators_.push_back({.count = count});
  }
}

void GroupState::CountPrefixes(const GroupState& distinct, size_t begin) {
  for (size_t id = begin; id < distinct.size(); ++id) {
    const auto keys = distinct.Key(id).first(key_count_);
    const auto valid = distinct.Valid(id).first(key_count_);
    uint64_t hash = 0;
    for (size_t c = 0; c < key_count_; ++c) hash = HashGroupKey(hash, keys[c], valid[c]);
    ++accumulators_[FindOrInsert(keys, valid, hash)].count;
  }
}

bool GroupState::AccumulateNarrowSum(std::span<const Column> input, uint64_t begin, uint64_t count) {
  if (aggregate_count_ != 1 || key_count_ != 1) return false;
  const auto& sum = *plan.values.front();
  if (sum.op != Op::Sum || sum.type.id() != TypeId::Decimal128 || sum.left->op != Op::Column) return false;
  const auto& col = input[sum.left->column];
  if ((col.value_width != 4 && col.value_width != 8) || col.validity.size()) return false;
  scratch.ids.resize(count);
  if (!MapFixedKeys(input, begin, count, {})) return false;
  if (!count) return true;
  // A morsel of signed 32/64-bit lanes fits in a signed 128-bit partial.
  const IntegerKeyLanes lanes{col.values.data(), nullptr, col.offset + begin, col.value_width};
  auto add_runs = [&]<typename T>() {
    size_t row = 0;
    while (row < count) {
      const auto id = scratch.ids[row];
      const size_t start = row;
      Int128 partial = 0;
      do { partial += lanes.Read<T>(row++); } while (row < count && scratch.ids[row] == id);
      auto& n = accumulators_[id].count;
      if (row - start > UINT64_MAX - n) throw EngineError(ErrorCode::Invalid, "decimal sum row count overflow");
      n += row - start;
      decimal_sums_[id].Add(partial);
    }
  };
  if (col.value_width == 8) add_runs.template operator()<int64_t>();
  else add_runs.template operator()<int32_t>();
  return true;
}

void GroupState::MergeDistinctWords(const GroupState& other, size_t begin, size_t count) {
  for (size_t w = begin; w < begin + count; ++w) {
    auto missing = other.distinct_bits_[w] & ~distinct_bits_[w];
    distinct_bits_[w] |= missing;
    while (missing) {
      const auto value = distinct_base_ + static_cast<int64_t>(w * 64 + std::countr_zero(missing));
      keys_.push_back(value);
      hashes_.push_back(HashNumericGroupKey(value, true));
      missing &= missing - 1;
    }
  }
  valid_.resize(size(), 1);
}

void GroupState::AddDistinct(int64_t value) {
  const auto offset = uint64_t(value) - uint64_t(distinct_base_);
  auto& word = distinct_bits_[offset / 64];
  const uint64_t bit = uint64_t{1} << (offset % 64);
  if (word & bit) return;
  word |= bit;
  keys_.push_back(value);
  hashes_.push_back(HashNumericGroupKey(value, true));
}

void GroupState::Grow() {
  auto capacity = slots_.empty() ? 32 : CheckedSize(slots_.size(), 2);
  while (size() + 1 > capacity / 2) capacity = CheckedSize(capacity, 2);
  std::pmr::vector<uint32_t> slots(capacity, resource_);
  auto reindex = [&](size_t id) {
    auto slot = hashes_[id] & (capacity - 1);
    while (slots[slot]) slot = (slot + 1) & (capacity - 1);
    slots[slot] = static_cast<uint32_t>(id + 1);
  };
  if (!slots_.empty() && key_count_ >= 3 && plan.values.empty()) {
    // Tuples buffered for partition deduplication have no local slot. Adding
    // repeated copies here would create long runs of identical hashes.
    for (auto entry : slots_)
      if (entry) reindex(entry - 1);
  } else {
    for (size_t id = 0; id < size(); ++id) reindex(id);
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
  if (aggregate_count_) accumulators_.resize(CheckedSize(std::size_t(id) + 1, aggregate_count_));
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
  if (v.kind == Vector::Decimal32 || v.kind == Vector::Decimal64 || v.kind == Vector::Decimal128) {
    std::array<Int128, small_groups> sums{};
    std::array<unsigned, small_groups> counts{};
    auto accumulate = [&]<class T, bool nullable>() {
      const auto* data = v.values + v.offset * sizeof(T);
      for (size_t i = 0; i < ids.size(); ++i) {
        if constexpr (nullable)
          if (!bits::GetBit(v.validity, v.offset + i)) continue;
        const auto id = ids[i];
        T value;
        std::memcpy(&value, data + i * sizeof(T), sizeof(T));
        if constexpr (sizeof(T) == sizeof(Int128)) {
          // A partial can overflow even when later rows cancel it. Move its
          // exact previous value into the wide accumulator and start again.
          Int128 next;
          if (__builtin_add_overflow(sums[id], value, &next)) {
            Decimal(id, aggregate).Add(sums[id]);
            next = value;
          }
          sums[id] = next;
        } else {
          // A 512-row block of signed 32/64-bit lanes fits in 128 bits.
          sums[id] += value;
        }
        ++counts[id];
      }
    };
    auto visit = [&]<class T>() {
      if constexpr (sizeof(T) <= 8) {
        // Independent partials let adjacent rows update the same group without
        // waiting for the previous row's sum and count.
        if (!v.validity) {
          struct Partial {
            std::conditional_t<sizeof(T) == 4, int64_t, Int128> sum{};
            unsigned count{};
          };
          std::array<std::array<Partial, small_groups>, 4> partials{};
          const auto* data = v.values + v.offset * sizeof(T);
          for (size_t i = 0; i < ids.size(); ++i) {
            T value;
            std::memcpy(&value, data + i * sizeof(T), sizeof(T));
            auto& partial = partials[i % partials.size()][ids[i]];
            partial.sum += value;
            ++partial.count;
          }
          for (const auto& stripe : partials) {
            for (size_t id = 0; id < size(); ++id) {
              sums[id] += stripe[id].sum;
              counts[id] += stripe[id].count;
            }
          }
          return;
        }
      }
      if (v.validity) accumulate.template operator()<T, true>();
      else accumulate.template operator()<T, false>();
    };
    if (v.kind == Vector::Decimal128) visit.template operator()<Int128>();
    else if (v.kind == Vector::Decimal64) visit.template operator()<int64_t>();
    else visit.template operator()<int32_t>();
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

void GroupState::Partition(std::size_t begin, std::size_t count, Buckets& buckets, size_t prefix) const {
  const bool strings_in_key = std::ranges::any_of(plan.keys,
      [](const auto& key) { return key->type.has_byte_offsets(); });
  std::array<uint32_t, 256> text_hashes;
  std::bitset<256> known;
  const auto width = prefix ? prefix : key_count_;
  for (size_t i = begin; i < begin + count; ++i) {
    auto hash = static_cast<uint32_t>(hashes_[i]);
    if (strings_in_key || prefix) {
      // Use the text behind each context-local ID for partition membership.
      hash = 0;
      for (size_t c = 0; c < width; ++c) {
        const auto key = Key(i)[c];
        const bool valid = Valid(i)[c];
        uint32_t part;
        if (!plan.keys[c]->type.has_byte_offsets() || !valid) part = HashNumericGroupKey(key, valid);
        else if (uint64_t(key) < known.size() && known[key]) part = text_hashes[key];
        else {
          part = static_cast<uint32_t>(std::hash<std::string_view>{}(strings.Get(key)));
          if (uint64_t(key) < known.size()) {
            text_hashes[key] = part;
            known.set(key);
          }
        }
        hash ^= part + 0x9e3779b9u + (hash << 6) + (hash >> 2);
      }
    } else if (key_count_ == 1) {
      // Keep nearby integer keys together for ordered inputs such as lineitem.
      hash = HashNumericGroupKey(Key(i)[0] >> 8, true);
    }
    auto& bucket = buckets[hash % buckets.size()];
    bucket.push_back(static_cast<uint32_t>(i));
    // Joined rows can have the same prefix and different distinct suffixes.
    // Source-local intern IDs are sufficient for this adjacent equality check.
    if (prefix) {
      const auto key = Key(i).first(prefix);
      const auto valid = Valid(i).first(prefix);
      while (i + 1 < begin + count &&
             std::equal(key.begin(), key.end(), Key(i + 1).begin()) &&
             std::equal(valid.begin(), valid.end(), Valid(i + 1).begin()))
        bucket.push_back(static_cast<uint32_t>(++i));
    }
  }
}

void GroupState::Merge(const GroupState& other, std::size_t begin, std::size_t count,
                       std::span<const uint32_t> selected) {
  if (!count) return;
#if !defined(QUIXOTE_EXPERIMENTAL_ACERO_GROUPING)
  if (!distinct_bits_.empty()) {
    Grow();
    std::pmr::vector<uint64_t>(resource_).swap(distinct_bits_);
  }
#endif
  const bool remap = std::any_of(plan.keys.begin(), plan.keys.end(),
                                 [](const auto& key) { return key->type.has_byte_offsets(); });
  // Low-cardinality UTF-8 keys repeatedly visit the same source intern IDs.
  // Cache the translation only for this source and destination.
  std::array<int64_t, 256> translated;
  if (remap) translated.fill(-1);
  auto remap_strings = [&](std::span<int64_t> key, std::span<const uint8_t> valid) {
    GroupHash hash = 0;
    for (size_t c = 0; c < key_count_; ++c) {
      if (valid[c] && plan.keys[c]->type.has_byte_offsets()) {
        const auto local = static_cast<size_t>(key[c]);
        if (local >= translated.size()) key[c] = strings.Intern(other.strings.Get(local));
        else {
          auto& mapped = translated[local];
          if (mapped < 0) mapped = strings.Intern(other.strings.Get(local));
          key[c] = mapped;
        }
      }
#if defined(QUIXOTE_EXPERIMENTAL_ACERO_GROUPING)
      const auto part = HashNumericGroupKey(key[c], valid[c]);
      hash = c == 0 ? part : CombineGroupHashes(hash, part);
#else
      hash = HashGroupKey(hash, key[c], valid[c]);
#endif
    }
    return hash;
  };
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
        scratch.hashes[r] = remap_strings(std::span(scratch.keys).subspan(r * key_count_, key_count_),
                            valid.subspan(r * key_count_, key_count_));
      }
      keys = scratch.keys;
      hashes = scratch.hashes;
    }
    Map(keys, valid, hashes, std::span(scratch.ids).subspan(offset, n));
    offset += n;
  }
#endif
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
      hash = remap_strings(scratch.keys, valid);
      key = scratch.keys;
    }
    const auto id = FindOrInsert(key, valid, hash);
#endif
    MergeRow(id, other, i);
  }
}

void GroupState::MergeRow(size_t id, const GroupState& other, size_t i) {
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
      if (source.count > UINT64_MAX - target.count)
        throw EngineError(ErrorCode::Invalid, "decimal sum row count overflow");
      Decimal(id, c).Merge(other.Decimal(i, c));
    }
    target.count += source.count;
  }
}

void GroupState::DropLookup() {
#if defined(QUIXOTE_EXPERIMENTAL_ACERO_GROUPING)
  lookup_.reset();
  std::pmr::vector<GroupHash>(resource_).swap(hashes_);
#else
  std::pmr::vector<uint32_t>(resource_).swap(slots_);
  std::pmr::vector<uint64_t>(resource_).swap(distinct_bits_);
#endif
  scratch = GroupScratch(resource_);
}

void GroupState::Reset() {
  strings = StringPool(resource_, resource_);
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

std::optional<SumFilter> SumFilter::Bind(const BoundPlan& group, const BoundPlan* next) {
  if (!next || next->predicates.size() != 1 || group.keys.size() != 1 ||
      (group.keys[0]->type != Type::Int32 && group.keys[0]->type != Type::Int64) ||
      group.values.size() != 1 || group.values[0]->op != Op::Sum ||
      group.values[0]->type.id() != TypeId::Decimal128) return {};
  const auto& pred = *next->predicates[0];
  if (!pred.left || !pred.right) return {};
  const bool swapped = pred.left->op == Op::Literal;
  const auto& key = swapped ? *pred.right : *pred.left;
  const auto& lit = swapped ? *pred.left : *pred.right;
  if (key.op != Op::Column || key.column != 1 || lit.op != Op::Literal ||
      lit.type.id() != TypeId::Decimal128) return {};
  // Bits 0, 1 and 2 accept a sum below, equal to or above the constant.
  unsigned outcomes;
  switch (pred.op) {
    case Op::Less: outcomes = swapped ? 4 : 1; break;
    case Op::LessEqual: outcomes = swapped ? 6 : 3; break;
    case Op::Equal: outcomes = 2; break;
    case Op::NotEqual: outcomes = 5; break;
    default: return {};
  }
  Int128 value = lit.decimal;
  const int delta = key.type.scale() - lit.type.scale();
  if (delta >= 0) {
    if (__builtin_mul_overflow(value, DecimalPower(delta), &value)) return {};
  } else {
    const auto divisor = DecimalPower(-delta);
    if (value % divisor) return {};
    value /= divisor;
  }
  return SumFilter{value, outcomes};
}

std::optional<Batch> SumFilter::Reduce(const std::shared_ptr<QueryBudget>& budget, BudgetResource* resource,
                                      const GroupState& group, size_t begin, size_t count) const {
  std::array<uint32_t, 128> selected;
  std::array<Int128, 128> sums;
  size_t matches = 0;
  const auto type = group.plan.values[0]->type;
  for (size_t id = begin; id < begin + count; ++id) {
    if (!group.accumulators()[id].count) continue;
    Int128 value;
    if (!group.Decimal(id, 0).Get(type, value))
      throw EngineError(ErrorCode::Invalid, "decimal sum overflow");
    const int comparison = (value > constant) - (value < constant);
    if (!(outcomes & (1u << (1 + comparison)))) continue;
    if (matches == selected.size()) return ReduceGroups(budget, resource, group.plan, group, begin, count);
    sums[matches] = value;
    selected[matches++] = static_cast<uint32_t>(id);
  }
  if (!matches) return {};
  const auto& schema = group.plan.schema;
  const size_t width = schema.fields[0].type == Type::Int64 ? 8 : 4;
  auto keys = MutableBuffer::Allocate(budget, matches * width);
  auto totals = MutableBuffer::Allocate(budget, matches * sizeof(Int128));
  std::memcpy(totals.data(), sums.data(), totals.size());
  MutableBuffer validity;
  if (schema.fields[0].nullable) {
    validity = MutableBuffer::Allocate(budget, (matches + 7) / 8);
    std::memset(validity.data(), 0, validity.size());
  }
  for (size_t i = 0; i < matches; ++i) {
    const auto id = selected[i];
    const auto key = group.Key(id).front();
    if (width == 8) std::memcpy(keys.data() + i * 8, &key, 8);
    else {
      const auto narrow = static_cast<int32_t>(key);
      std::memcpy(keys.data() + i * 4, &narrow, 4);
    }
    if (validity.size())
      bits::SetBitTo(reinterpret_cast<uint8_t*>(validity.data()), i, group.Valid(id).front());
  }
  const Column columns[]{{std::move(keys).Freeze(), std::move(validity).Freeze()},
                         {std::move(totals).Freeze(), {}}};
  return MakeBatch(budget, schema, matches, columns);
}
}  // namespace quixote::detail
