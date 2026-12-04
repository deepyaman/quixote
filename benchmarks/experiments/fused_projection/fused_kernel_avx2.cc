// SPDX-License-Identifier: MIT
#include "fused_kernel.h"
#include <array>
#include <bit>
#include <cstring>
#include <immintrin.h>

namespace quixote::detail {
namespace {
constexpr auto compact = [] {
  std::array<std::array<uint32_t, 8>, 16> result{};
  for (unsigned mask = 0; mask < 16; ++mask) {
    unsigned out = 0;
    for (unsigned lane = 0; lane < 4; ++lane) {
      if (mask & (1U << lane)) {
        result[mask][out++] = lane * 2;
        result[mask][out++] = lane * 2 + 1;
      }
    }
  }
  return result;
}();

template <bool Less, bool PredicateLeft, bool PredicateRight>
uint64_t Filter(const std::byte* predicate, const std::byte* left,
    const std::byte* right, uint64_t rows, int64_t value, uint64_t capacity, std::byte* output) {
  uint64_t selected = 0, row = 0;
  const auto literal = _mm256_set1_epi64x(value);
  for (; row + 4 <= rows; row += 4) {
    const auto p = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(predicate + row * 8));
    const auto keep = Less ? _mm256_cmpgt_epi64(literal, p) : _mm256_cmpeq_epi64(literal, p);
    const auto mask = static_cast<unsigned>(_mm256_movemask_pd(_mm256_castsi256_pd(keep)));
    if (!mask) continue;
    const auto a = PredicateLeft ? p : _mm256_loadu_si256(reinterpret_cast<const __m256i*>(left + row * 8));
    const auto b = PredicateRight ? p : _mm256_loadu_si256(reinterpret_cast<const __m256i*>(right + row * 8));
    auto sum = _mm256_add_epi64(a, b);
    if (mask != 15) {
      const auto order = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(compact[mask].data()));
      sum = _mm256_permutevar8x32_epi32(sum, order);
    }
    const auto count = mask == 15 ? 4 : std::popcount(mask);
    if (mask == 15 || capacity - selected >= 4) {
      _mm256_storeu_si256(reinterpret_cast<__m256i*>(output + selected * 8), sum);
    } else {
      std::array<uint64_t, 4> tail;
      _mm256_storeu_si256(reinterpret_cast<__m256i*>(tail.data()), sum);
      std::memcpy(output + selected * 8, tail.data(), count * 8);
    }
    selected += count;
  }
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
  uint64_t row = 0;
  const auto literal = _mm256_set1_epi64x(value);
  auto a = _mm256_setzero_si256(), b = a, c = a, d = a;
  const auto compare = [&](uint64_t position) {
    const auto input = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + position * 8));
    return Less ? _mm256_cmpgt_epi64(literal, input) : _mm256_cmpeq_epi64(literal, input);
  };
  for (; row + 16 <= rows; row += 16) {
    a = _mm256_sub_epi64(a, compare(row));
    b = _mm256_sub_epi64(b, compare(row + 4));
    c = _mm256_sub_epi64(c, compare(row + 8));
    d = _mm256_sub_epi64(d, compare(row + 12));
  }
  auto counts = _mm256_add_epi64(_mm256_add_epi64(a, b), _mm256_add_epi64(c, d));
  for (; row + 4 <= rows; row += 4) counts = _mm256_sub_epi64(counts, compare(row));
  std::array<uint64_t, 4> lanes;
  _mm256_storeu_si256(reinterpret_cast<__m256i*>(lanes.data()), counts);
  uint64_t selected = lanes[0] + lanes[1] + lanes[2] + lanes[3];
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
uint64_t CountInt64Avx2(const std::byte* data, uint64_t rows, int64_t value, bool less) noexcept {
  return less ? CountMatches<true>(data, rows, value) : CountMatches<false>(data, rows, value);
}
uint64_t FilterAddInt64Avx2(const std::byte* predicate, const std::byte* left,
    const std::byte* right, uint64_t rows, int64_t value, bool less, uint64_t capacity,
    std::byte* output) noexcept {
  return less ? Dispatch<true>(predicate, left, right, rows, value, capacity, output)
              : Dispatch<false>(predicate, left, right, rows, value, capacity, output);
}
}
