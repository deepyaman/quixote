// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <bit>
#include <cstdint>
#include <memory_resource>
#include <span>
#include <vector>

namespace quixote::detail {
struct GroupControlMask {
  uint16_t matches = 0, empty = 0;
};

inline GroupControlMask MatchGroupControl(const uint8_t* control, uint8_t tag) {
  GroupControlMask result;
  for (unsigned lane = 0; lane < 16; ++lane) {
    result.matches |= uint16_t(control[lane] == tag) << lane;
    result.empty |= uint16_t(control[lane] == 0x80) << lane;
  }
  return result;
}

// Dense payloads live in GroupState. This index owns only fingerprints and IDs.
// No erasure: the first group with an empty slot terminates an unsuccessful probe.
class GroupIndex {
 public:
  static constexpr uint32_t missing = UINT32_MAX;
  struct Lookup { uint32_t id; std::size_t slot; };
  explicit GroupIndex(std::pmr::memory_resource* resource)
      : control_(resource), slots_(resource) {}
  bool NeedsGrowth(std::size_t next_size) const { return next_size > control_.size() / 2; }
  void Grow(std::span<const uint64_t> hashes);
  void Reset();

  template <typename Equal>
  Lookup Find(uint64_t hash, Equal equal) const {
    if (control_.empty()) return {missing, 0};
    auto base = Start(hash, control_.size());
    for (;;) {
      auto mask = MatchGroupControl(control_.data() + base, Tag(hash));
      while (mask.matches) {
        const auto slot = base + std::countr_zero(mask.matches);
        if (equal(slots_[slot])) return {slots_[slot], slot};
        mask.matches &= mask.matches - 1;
      }
      if (mask.empty) return {missing, base + std::countr_zero(mask.empty)};
      base = (base + 16) & (control_.size() - 1);
    }
  }
  void Insert(std::size_t slot, uint64_t hash, uint32_t id) {
    slots_[slot] = id;
    control_[slot] = Tag(hash);
  }
 private:
  static uint8_t Tag(uint64_t hash) { return hash >> 57; }
  static std::size_t Start(uint64_t hash, std::size_t capacity) {
    return (hash & (capacity / 16 - 1)) * 16;
  }
  std::pmr::vector<uint8_t> control_;
  std::pmr::vector<uint32_t> slots_;
};
}  // namespace quixote::detail
