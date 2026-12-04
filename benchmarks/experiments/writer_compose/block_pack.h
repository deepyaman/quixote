// SPDX-License-Identifier: MIT
#pragma once
#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#if defined(__x86_64__) && defined(__GNUC__)
#include <immintrin.h>
#elif defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace quixote::detail::parquet_write {
// Destination has capacity for length values. Its unpublished suffix may be
// overwritten. The destination level range starts cleared; other bits survive.
inline std::size_t PackScalar(const std::byte* values, const uint8_t* validity,
    std::size_t offset, std::size_t length, std::byte* output, uint8_t* levels,
    std::size_t level_offset) {
  std::size_t count = 0;
  for (std::size_t i = 0; i < length; ++i) {
    if (!validity || (validity[(offset + i) / 8] & (1U << ((offset + i) % 8)))) {
      levels[(level_offset + i) / 8] |= 1U << ((level_offset + i) % 8);
      std::memcpy(output + count * 8, values + i * 8, 8);
      ++count;
    }
  }
  return count;
}

struct Permutations {
  std::array<std::array<uint8_t, 32>, 16> bytes{};
  std::array<std::array<uint32_t, 8>, 16> words{};
};
inline constexpr auto permutations = [] {
  Permutations table;
  for (unsigned mask = 0; mask < 16; ++mask) {
    unsigned out = 0;
    for (unsigned lane = 0; lane < 4; ++lane) {
      if (!(mask & (1U << lane))) continue;
      for (unsigned byte = 0; byte < 8; ++byte) table.bytes[mask][out * 8 + byte] = lane * 8 + byte;
      table.words[mask][out * 2] = lane * 2;
      table.words[mask][out * 2 + 1] = lane * 2 + 1;
      ++out;
    }
  }
  return table;
}();

#if defined(__x86_64__) && defined(__GNUC__)
__attribute__((target("avx2")))
#endif
inline void StoreFour(const std::byte* values, unsigned mask, std::byte* output) {
  if (mask == 15) {
    std::memcpy(output, values, 32);
  } else if (mask) {
#if defined(__x86_64__) && defined(__GNUC__)
    const auto data = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(values));
    const auto order = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(permutations.words[mask].data()));
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(output), _mm256_permutevar8x32_epi32(data, order));
#elif defined(__aarch64__)
    const uint8x16x2_t data{{vld1q_u8(reinterpret_cast<const uint8_t*>(values)),
                           vld1q_u8(reinterpret_cast<const uint8_t*>(values + 16))}};
    const auto* order = permutations.bytes[mask].data();
    vst1q_u8(reinterpret_cast<uint8_t*>(output), vqtbl2q_u8(data, vld1q_u8(order)));
    vst1q_u8(reinterpret_cast<uint8_t*>(output + 16), vqtbl2q_u8(data, vld1q_u8(order + 16)));
#else
    unsigned out = 0;
    for (unsigned lane = 0; lane < 4; ++lane)
      if (mask & (1U << lane)) {
        std::memcpy(output + out * 8, values + lane * 8, 8);
        ++out;
      }
#endif
  }
}

#if defined(__x86_64__) && defined(__GNUC__)
__attribute__((target("avx2")))
#endif
inline std::size_t PackFour(const std::byte* values, const uint8_t* validity,
    std::size_t offset, std::size_t length, std::byte* output, uint8_t* levels,
    std::size_t level_offset) {
  std::size_t count = 0, i = 0;
  for (; length - i >= 4; i += 4) {
    const auto bit = offset + i;
    unsigned mask = 15;
    if (validity) {
      mask = validity[bit / 8] >> (bit % 8);
      if (bit % 8 > 4) mask |= unsigned(validity[bit / 8 + 1]) << (8 - bit % 8);
      mask &= 15;
    }
    const auto dest_bit = level_offset + i;
    levels[dest_bit / 8] |= mask << (dest_bit % 8);
    if (dest_bit % 8 > 4) levels[dest_bit / 8 + 1] |= mask >> (8 - dest_bit % 8);
    StoreFour(values + i * 8, mask, output + count * 8);
    count += std::popcount(mask);
  }
  return count + PackScalar(values + i * 8, validity, offset + i, length - i,
                             output + count * 8, levels, level_offset + i);
}

inline std::size_t PackNative(const std::byte* values, const uint8_t* validity,
    std::size_t offset, std::size_t length, std::byte* output, uint8_t* levels,
    std::size_t level_offset) {
#if !defined(QUIXOTE_DISABLE_WRITER_PACK_SIMD)
#if defined(__x86_64__) && defined(__GNUC__)
  if (__builtin_cpu_supports("avx2"))
#elif defined(__aarch64__)
  if (true)
#else
  if (false)
#endif
    return PackFour(values, validity, offset, length, output, levels, level_offset);
#endif
  return PackScalar(values, validity, offset, length, output, levels, level_offset);
}

struct SelectedValues { std::size_t values, rows; };
// Stop at capacity values or length rows. Only the returned value prefix is
// published; SIMD stores may overwrite the unpublished suffix within capacity.
inline SelectedValues SelectValuesScalar(const std::byte* values, const uint8_t* validity,
    std::size_t offset, std::size_t length, std::byte* output, std::size_t capacity) {
  if (!validity) {
    const auto count = std::min(length, capacity);
    if (count) std::memcpy(output, values, count * 8);
    return {count, count};
  }
  std::size_t count = 0, row = 0;
  for (; row < length && count < capacity; ++row) {
    if (validity[(offset + row) / 8] & (1U << ((offset + row) % 8))) {
      std::memcpy(output + count * 8, values + row * 8, 8);
      ++count;
    }
  }
  return {count, row};
}
#if defined(__x86_64__) && defined(__GNUC__)
__attribute__((target("avx2")))
#endif
inline SelectedValues SelectValuesFour(const std::byte* values, const uint8_t* validity,
    std::size_t offset, std::size_t length, std::byte* output, std::size_t capacity) {
  std::size_t count = 0, row = 0;
  for (; length - row >= 4 && capacity - count >= 4; row += 4) {
    const auto bit = offset + row;
    unsigned mask = 15;
    if (validity) {
      mask = validity[bit / 8] >> (bit % 8);
      if (bit % 8 > 4) mask |= unsigned(validity[bit / 8 + 1]) << (8 - bit % 8);
      mask &= 15;
    }
    StoreFour(values + row * 8, mask, output + count * 8);
    count += std::popcount(mask);
  }
  const auto tail = SelectValuesScalar(values + row * 8, validity, offset + row,
      length - row, output + count * 8, capacity - count);
  return {count + tail.values, row + tail.rows};
}
inline SelectedValues SelectValuesNative(const std::byte* values, const uint8_t* validity,
    std::size_t offset, std::size_t length, std::byte* output, std::size_t capacity) {
#if !defined(QUIXOTE_DISABLE_WRITER_PACK_SIMD)
#if defined(__x86_64__) && defined(__GNUC__)
  if (__builtin_cpu_supports("avx2"))
#elif defined(__aarch64__)
  if (true)
#else
  if (false)
#endif
    return SelectValuesFour(values, validity, offset, length, output, capacity);
#endif
  return SelectValuesScalar(values, validity, offset, length, output, capacity);
}
}  // namespace quixote::detail::parquet_write
