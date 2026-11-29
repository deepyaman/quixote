// SPDX-License-Identifier: Apache-2.0
#include "simd_filter.h"
#include "vendor/arrow/bit_util.h"
#include <array>
#include <bit>
#include <cstring>
#if defined(QUIXOTE_HAS_AVX2_SELECTION)
#include "selection_avx2.h"
#endif
#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace quixote::detail {
namespace {
#if defined(__aarch64__) && defined(__ARM_NEON) && !defined(QUIXOTE_MASKS_PORTABLE)
constexpr auto compact_indices = [] {
  std::array<std::array<uint32_t, 4>, 16> indices{};
  for (unsigned mask = 0; mask < 16; ++mask) {
    unsigned selected = 0;
    for (unsigned lane = 0; lane < 4; ++lane) {
      if (mask & (1U << lane)) indices[mask][selected++] = lane;
    }
  }
  return indices;
}();

template <bool Less, bool Nullable = false>
uint64_t CompactNeon(const std::byte* data, uint64_t count, int64_t value,
                     std::byte* output, const uint8_t* validity = nullptr,
                     uint64_t offset = 0) {
  uint64_t row = 0, selected = 0;
  const auto select_lane = [&] {
    int64_t lane;
    std::memcpy(&lane, data + row * 8, 8);
    const uint32_t index = row;
    std::memcpy(output + 4 * selected, &index, 4);
    bool keep = Less ? lane < value : lane == value;
    if constexpr (Nullable) keep = keep && bits::GetBit(validity, offset + row);
    selected += keep;
  };
  if constexpr (Nullable) {
    // Align to a validity nibble so every four-row mask needs only one byte.
    for (; row < count && (offset + row) % 4; ++row) select_lane();
  }
  const auto scalar = vdupq_n_s64(value);
  const uint32x4_t weights{1, 2, 4, 8};
  for (; row + 4 <= count; row += 4) {
    int64x2_t a, b;
    std::memcpy(&a, data + row * 8, 16);
    std::memcpy(&b, data + row * 8 + 16, 16);
    const auto c0 = Less ? vcltq_s64(a, scalar) : vceqq_s64(a, scalar);
    const auto c1 = Less ? vcltq_s64(b, scalar) : vceqq_s64(b, scalar);
    const auto flags = vcombine_u32(vmovn_u64(c0), vmovn_u64(c1));
    auto mask = vaddvq_u32(vandq_u32(flags, weights));
    if constexpr (Nullable) {
      const auto bit = offset + row;
      mask &= validity[bit / 8] >> (bit % 8);
    }
    const auto indices = vaddq_u32(vld1q_u32(compact_indices[mask].data()), vdupq_n_u32(row));
    // selected <= row, so this full store stays within the count-sized output.
    std::memcpy(output + 4 * selected, &indices, sizeof(indices));
    selected += std::popcount(mask);
  }
  for (; row < count; ++row) select_lane();
  return selected;
}
#endif

}
uint64_t SelectInt64(const std::byte* data, uint64_t count, int64_t value, bool less,
                     std::byte* output, const uint8_t* validity, uint64_t offset) {
#if defined(QUIXOTE_HAS_AVX2_SELECTION) && !defined(QUIXOTE_MASKS_PORTABLE)
  if (__builtin_cpu_supports("avx2") && __builtin_cpu_supports("popcnt"))
    return SelectInt64Avx2(data, count, value, less, output, validity, offset);
#elif defined(__aarch64__) && defined(__ARM_NEON) && !defined(QUIXOTE_MASKS_PORTABLE)
  if (validity)
    return less ? CompactNeon<true, true>(data, count, value, output, validity, offset)
                : CompactNeon<false, true>(data, count, value, output, validity, offset);
  return less ? CompactNeon<true>(data, count, value, output) : CompactNeon<false>(data, count, value, output);
#endif
  uint64_t selected = 0;
  for (uint64_t row = 0; row < count; ++row) {
    int64_t lane;
    std::memcpy(&lane, data + row * 8, 8);
    if ((less ? lane < value : lane == value) && (!validity || bits::GetBit(validity, offset + row))) {
      const uint32_t index = row;
      std::memcpy(output + 4 * selected++, &index, 4);
    }
  }
  return selected;
}
}
