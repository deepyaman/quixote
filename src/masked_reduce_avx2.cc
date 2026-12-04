// SPDX-License-Identifier: MIT
#include "masked_reduce.h"
#include "kernels.h"
#include <cstring>
#include <immintrin.h>

namespace quixote::detail {
namespace {
uint64_t Horizontal(__m256i value) noexcept {
  const auto halves = _mm_add_epi64(_mm256_castsi256_si128(value), _mm256_extracti128_si256(value, 1));
  return static_cast<uint64_t>(_mm_cvtsi128_si64(_mm_add_epi64(halves, _mm_srli_si128(halves, 8))));
}

template <bool Less>
Accumulator Reduce(const std::byte* predicate, const std::byte* left,
    const std::byte* right, uint64_t rows, int64_t value) noexcept {
  auto sum0 = _mm256_setzero_si256(), sum1 = _mm256_setzero_si256();
  auto count0 = _mm256_setzero_si256(), count1 = _mm256_setzero_si256();
  const auto scalar = _mm256_set1_epi64x(value);
  uint64_t row = 0;
  for (; rows - row >= 8; row += 8) {
    const auto p0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(predicate + row * 8));
    const auto p1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(predicate + (row + 4) * 8));
    const auto a0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(left + row * 8));
    const auto a1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(left + (row + 4) * 8));
    const auto b0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(right + row * 8));
    const auto b1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(right + (row + 4) * 8));
    const auto mask0 = Less ? _mm256_cmpgt_epi64(scalar, p0) : _mm256_cmpeq_epi64(p0, scalar);
    const auto mask1 = Less ? _mm256_cmpgt_epi64(scalar, p1) : _mm256_cmpeq_epi64(p1, scalar);
    sum0 = _mm256_add_epi64(sum0, _mm256_and_si256(mask0, _mm256_add_epi64(a0, b0)));
    sum1 = _mm256_add_epi64(sum1, _mm256_and_si256(mask1, _mm256_add_epi64(a1, b1)));
    count0 = _mm256_sub_epi64(count0, mask0);
    count1 = _mm256_sub_epi64(count1, mask1);
  }
  Accumulator result{Horizontal(_mm256_add_epi64(sum0, sum1)),
                     Horizontal(_mm256_add_epi64(count0, count1))};
  for (; row < rows; ++row) {
    int64_t p;
    std::memcpy(&p, predicate + row * 8, 8);
    if (Less ? p < value : p == value) {
      uint64_t a, b;
      std::memcpy(&a, left + row * 8, 8);
      std::memcpy(&b, right + row * 8, 8);
      result.sum += a + b;
      ++result.count;
    }
  }
  return result;
}
}
Accumulator FilterSumInt64Avx2(const std::byte* predicate, const std::byte* left,
    const std::byte* right, uint64_t rows, int64_t value, bool less) noexcept {
  return less ? Reduce<true>(predicate, left, right, rows, value)
              : Reduce<false>(predicate, left, right, rows, value);
}
}
