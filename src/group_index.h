// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <bit>
#include <cstdint>
#include <memory_resource>
#include <span>
#include <vector>
#if defined(__SSE2__)
#include <emmintrin.h>
#elif defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace quixote::detail {
struct GroupControlMask {
  uint16_t matches = 0, empty = 0;
};

inline GroupControlMask MatchGroupControlScalar(const uint8_t* control, uint8_t tag) {
  GroupControlMask result;
  for (unsigned lane = 0; lane < 16; ++lane) {
    result.matches |= uint16_t(control[lane] == tag) << lane;
    result.empty |= uint16_t(control[lane] == 0x80) << lane;
  }
  return result;
}

inline GroupControlMask MatchGroupControl(const uint8_t* control, uint8_t tag) {
#if defined(__SSE2__)
  const auto bytes = _mm_loadu_si128(reinterpret_cast<const __m128i*>(control));
  return {static_cast<uint16_t>(_mm_movemask_epi8(_mm_cmpeq_epi8(bytes, _mm_set1_epi8(tag)))),
          static_cast<uint16_t>(_mm_movemask_epi8(_mm_cmpeq_epi8(bytes, _mm_set1_epi8(-128))))};
#elif defined(__aarch64__) && defined(__ARM_NEON)
  const auto bytes = vld1q_u8(control);
  const uint8x16_t weights{1, 2, 4, 8, 16, 32, 64, 128, 1, 2, 4, 8, 16, 32, 64, 128};
  const auto mask = [&](uint8x16_t match) -> uint16_t {
    const auto bits = vandq_u8(match, weights);
    return uint16_t(vaddv_u8(vget_low_u8(bits))) |
        (uint16_t(vaddv_u8(vget_high_u8(bits))) << 8);
  };
  return {mask(vceqq_u8(bytes, vdupq_n_u8(tag))), mask(vceqq_u8(bytes, vdupq_n_u8(0x80)))};
#else
  return MatchGroupControlScalar(control, tag);
#endif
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
  uint32_t HomeEntry(uint64_t hash) const {
    return slots_.empty() ? 0 : slots_[hash & (slots_.size() - 1)];
  }

  template <typename Equal>
  Lookup Find(uint64_t hash, Equal equal) const {
    if (control_.empty()) return {missing, 0};
    auto base = Start(hash, control_.size());
    const auto lane = hash & 15;
    for (;;) {
      const auto home = base + lane;
      const auto entry = slots_[home];
      // With no erasure, an empty home cannot hide a displaced equal key.
      if (!entry) return {missing, home};
      if (equal(entry - 1)) return {entry - 1, home};
      auto mask = MatchGroupControl(control_.data() + base, Tag(hash));
      mask.matches &= ~(uint16_t(1) << lane);
      while (mask.matches) {
        const auto slot = base + std::countr_zero(mask.matches);
        if (equal(slots_[slot] - 1)) return {slots_[slot] - 1, slot};
        mask.matches &= mask.matches - 1;
      }
      if (mask.empty) return {missing, base + EmptyLane(mask.empty, lane)};
      base = (base + 16) & (control_.size() - 1);
    }
  }
  void Insert(std::size_t slot, uint64_t hash, uint32_t id) {
    slots_[slot] = id + 1;
    control_[slot] = Tag(hash);
  }
 private:
  static uint8_t Tag(uint64_t hash) { return hash >> 57; }
  static std::size_t Start(uint64_t hash, std::size_t capacity) {
    return (hash & (capacity - 1)) & ~std::size_t(15);
  }
  static std::size_t EmptyLane(uint16_t empty, unsigned start) {
    return (std::countr_zero(std::rotr(empty, int(start))) + start) & 15;
  }
  std::pmr::vector<uint8_t> control_;
  std::pmr::vector<uint32_t> slots_;
};
}  // namespace quixote::detail
