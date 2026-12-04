// SPDX-License-Identifier: MIT
#include "fused_kernel.h"
#include <array>
#include <bit>
#include <cstring>
#if defined(__aarch64__) && !defined(QUIXOTE_FUSED_PORTABLE)
#include <arm_neon.h>
#endif

namespace quixote::detail {
#if defined(QUIXOTE_FUSED_AVX2) && !defined(QUIXOTE_FUSED_PORTABLE)
uint64_t CountInt64Avx2(const std::byte*, uint64_t, int64_t, bool) noexcept;
uint64_t FilterAddInt64Avx2(const std::byte*, const std::byte*, const std::byte*,
    uint64_t, int64_t, bool, uint64_t, std::byte*) noexcept;
#endif
namespace {
#if defined(__aarch64__) && !defined(QUIXOTE_FUSED_PORTABLE)
constexpr auto compact = [] {
  std::array<std::array<uint8_t, 32>, 16> result{};
  for (unsigned mask = 0; mask < 16; ++mask) {
    unsigned out = 0;
    for (unsigned lane = 0; lane < 4; ++lane)
      if (mask & (1U << lane))
        for (unsigned byte = 0; byte < 8; ++byte) result[mask][out++] = lane * 8 + byte;
  }
  return result;
}();
#endif
template <bool Less, bool PredicateLeft, bool PredicateRight>
uint64_t Filter(const std::byte* predicate, const std::byte* left,
    const std::byte* right, uint64_t rows, int64_t value, uint64_t capacity, std::byte* output) {
  uint64_t selected = 0, row = 0;
#if defined(__aarch64__) && !defined(QUIXOTE_FUSED_PORTABLE)
  const auto literal = vdupq_n_s64(value);
  const uint64x2_t weights0{1, 2}, weights1{4, 8};
  for (; row + 4 <= rows; row += 4) {
    int64x2_t p0, p1;
    std::memcpy(&p0, predicate + row * 8, 16);
    std::memcpy(&p1, predicate + (row + 2) * 8, 16);
    const auto c0 = Less ? vcltq_s64(p0, literal) : vceqq_s64(p0, literal);
    const auto c1 = Less ? vcltq_s64(p1, literal) : vceqq_s64(p1, literal);
    const auto mask = static_cast<unsigned>(vaddvq_u64(vorrq_u64(
        vandq_u64(c0, weights0), vandq_u64(c1, weights1))));
    if (!mask) continue;
    uint64x2_t a0, a1, b0, b1;
    if constexpr (PredicateLeft) {
      a0 = vreinterpretq_u64_s64(p0); a1 = vreinterpretq_u64_s64(p1);
    } else {
      std::memcpy(&a0, left + row * 8, 16);
      std::memcpy(&a1, left + (row + 2) * 8, 16);
    }
    if constexpr (PredicateRight) {
      b0 = vreinterpretq_u64_s64(p0); b1 = vreinterpretq_u64_s64(p1);
    } else {
      std::memcpy(&b0, right + row * 8, 16);
      std::memcpy(&b1, right + (row + 2) * 8, 16);
    }
    auto lo = vreinterpretq_u8_u64(vaddq_u64(a0, b0));
    auto hi = vreinterpretq_u8_u64(vaddq_u64(a1, b1));
    if (mask != 15) {
      const uint8x16x2_t values{{lo, hi}};
      lo = vqtbl2q_u8(values, vld1q_u8(compact[mask].data()));
      hi = vqtbl2q_u8(values, vld1q_u8(compact[mask].data() + 16));
    }
    const auto count = mask == 15 ? 4 : std::popcount(mask);
    if (mask == 15 || capacity - selected >= 4) {
      std::memcpy(output + selected * 8, &lo, 16);
      std::memcpy(output + selected * 8 + 16, &hi, 16);
    } else {
      std::array<std::byte, 32> tail;
      std::memcpy(tail.data(), &lo, 16);
      std::memcpy(tail.data() + 16, &hi, 16);
      std::memcpy(output + selected * 8, tail.data(), count * 8);
    }
    selected += count;
  }
#endif
  for (; row < rows; ++row) {
    int64_t p;
    std::memcpy(&p, predicate + row * 8, 8);
    if (Less ? p < value : p == value) {
      uint64_t a, b;
      if constexpr (PredicateLeft) a = std::bit_cast<uint64_t>(p);
      else std::memcpy(&a, left + row * 8, 8);
      if constexpr (PredicateRight) b = std::bit_cast<uint64_t>(p);
      else std::memcpy(&b, right + row * 8, 8);
      const auto sum = a + b;
      std::memcpy(output + selected++ * 8, &sum, 8);
    }
  }
  return selected;
}
template <bool Less>
uint64_t CountMatches(const std::byte* data, uint64_t rows, int64_t value) {
  uint64_t row = 0, selected = 0;
#if defined(__aarch64__) && !defined(QUIXOTE_FUSED_PORTABLE)
  const auto literal = vdupq_n_s64(value);
  auto a = vdupq_n_u64(0), b = a, c = a, d = a;
  const auto compare = [&](uint64_t position) {
    int64x2_t input;
    std::memcpy(&input, data + position * 8, 16);
    return Less ? vcltq_s64(input, literal) : vceqq_s64(input, literal);
  };
  for (; row + 8 <= rows; row += 8) {
    a = vsubq_u64(a, compare(row));
    b = vsubq_u64(b, compare(row + 2));
    c = vsubq_u64(c, compare(row + 4));
    d = vsubq_u64(d, compare(row + 6));
  }
  auto counts = vaddq_u64(vaddq_u64(a, b), vaddq_u64(c, d));
  for (; row + 2 <= rows; row += 2) counts = vsubq_u64(counts, compare(row));
  selected = vaddvq_u64(counts);
#endif
  for (; row < rows; ++row) {
    int64_t input;
    std::memcpy(&input, data + row * 8, 8);
    selected += Less ? input < value : input == value;
  }
  return selected;
}
template <bool Less>
uint64_t Dispatch(const std::byte* predicate, const std::byte* left,
    const std::byte* right, uint64_t rows, int64_t value, uint64_t capacity, std::byte* output) {
  if (predicate == left) {
    if (predicate == right) return Filter<Less, true, true>(predicate, left, right, rows, value, capacity, output);
    return Filter<Less, true, false>(predicate, left, right, rows, value, capacity, output);
  }
  if (predicate == right) return Filter<Less, false, true>(predicate, left, right, rows, value, capacity, output);
  return Filter<Less, false, false>(predicate, left, right, rows, value, capacity, output);
}
}

[[gnu::noinline]] uint64_t CountInt64(const std::byte* data, uint64_t rows,
    int64_t value, bool less) noexcept {
#if defined(QUIXOTE_FUSED_AVX2) && !defined(QUIXOTE_FUSED_PORTABLE)
  if (__builtin_cpu_supports("avx2") && __builtin_cpu_supports("popcnt"))
    return CountInt64Avx2(data, rows, value, less);
#endif
  return less ? CountMatches<true>(data, rows, value) : CountMatches<false>(data, rows, value);
}

[[gnu::noinline]] uint64_t FilterAddInt64(const std::byte* predicate, const std::byte* left,
    const std::byte* right, uint64_t rows, int64_t value, bool less, uint64_t capacity,
    std::byte* output) noexcept {
#if defined(QUIXOTE_FUSED_AVX2) && !defined(QUIXOTE_FUSED_PORTABLE)
  if (__builtin_cpu_supports("avx2") && __builtin_cpu_supports("popcnt"))
    return FilterAddInt64Avx2(predicate, left, right, rows, value, less, capacity, output);
#endif
  return less ? Dispatch<true>(predicate, left, right, rows, value, capacity, output)
              : Dispatch<false>(predicate, left, right, rows, value, capacity, output);
}
}
