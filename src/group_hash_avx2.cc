// SPDX-License-Identifier: Apache-2.0
#include <cstddef>
#include <cstdint>
#include <immintrin.h>

namespace quixote::detail {
size_t HashGroupKeysAvx2(const int64_t* values, size_t count, uint32_t* hashes) {
  constexpr uint64_t prime = 11400714785074694791ULL;
  const auto low = _mm256_set1_epi32(static_cast<int>(prime));
  const auto high = _mm256_set1_epi32(static_cast<int>(prime >> 32));
  const auto reverse = _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12);
  size_t i = 0;
  for (; i + 4 <= count; i += 4) {
    const auto v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(values + i));
    const auto carry = _mm256_srli_epi64(_mm256_mul_epu32(v, low), 32);
    const auto cross = _mm256_add_epi32(_mm256_mullo_epi32(v, high),
                                        _mm256_mullo_epi32(_mm256_srli_epi64(v, 32), low));
    const auto result = _mm256_permutevar8x32_epi32(_mm256_add_epi32(cross, carry),
                                                      _mm256_setr_epi32(0, 2, 4, 6, 0, 0, 0, 0));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(hashes + i),
                     _mm_shuffle_epi8(_mm256_castsi256_si128(result), reverse));
  }
  return i;
}
}
