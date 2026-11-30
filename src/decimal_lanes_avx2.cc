// SPDX-License-Identifier: Apache-2.0
#include "decimal_lanes.h"
#include <immintrin.h>

namespace quixote::detail {
size_t DecimalLanesAvx2(Op op, DecimalLanes a, DecimalLanes b, int64_t min, int64_t max,
                        std::span<int64_t> out) {
  const auto load = [](DecimalLanes v, size_t i, __m256i& result) {
    if (!v.width) {
      result = _mm256_set1_epi64x(v.literal);
    } else if (v.width == 4) {
      result = _mm256_cvtepi32_epi64(_mm_loadu_si128(reinterpret_cast<const __m128i*>(v.data + i * 4)));
    } else if (v.width == 8) {
      result = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(v.data + i * 8));
    } else {
      const auto* ptr = reinterpret_cast<const __m256i*>(v.data + i * 16);
      const auto x = _mm256_loadu_si256(ptr), y = _mm256_loadu_si256(ptr + 1);
      result = _mm256_permute4x64_epi64(_mm256_unpacklo_epi64(x, y), 0xd8);
      const auto high = _mm256_permute4x64_epi64(_mm256_unpackhi_epi64(x, y), 0xd8);
      const auto fits = _mm256_cmpeq_epi64(high, _mm256_cmpgt_epi64(_mm256_setzero_si256(), result));
      if (_mm256_movemask_pd(_mm256_castsi256_pd(fits)) != 15) return false;
    }
    return true;
  };
  size_t i = 0;
  for (; i + 4 <= out.size(); i += 4) {
    __m256i x, y;
    if (!load(a, i, x) || !load(b, i, y)) break;
    __m256i value, overflow;
    if (op == Op::Multiply) {
      // AVX2 widens signed 32-bit products into exact signed 64-bit lanes.
      const auto fits = [](__m256i z) {
        const auto sign = _mm256_srai_epi32(z, 31);
        return _mm256_cmpeq_epi64(z, _mm256_blend_epi32(z, _mm256_slli_epi64(sign, 32), 0xaa));
      };
      if (_mm256_movemask_pd(_mm256_castsi256_pd(_mm256_and_si256(fits(x), fits(y)))) != 15) break;
      value = _mm256_mul_epi32(x, y);
      overflow = _mm256_setzero_si256();
    } else {
      auto different = _mm256_xor_si256(x, y);
      value = op == Op::Add ? _mm256_add_epi64(x, y) : _mm256_sub_epi64(x, y);
      auto changed = _mm256_xor_si256(x, value);
      overflow = op == Op::Add ? _mm256_andnot_si256(different, changed) : _mm256_and_si256(different, changed);
    }
    const auto outside = _mm256_or_si256(_mm256_cmpgt_epi64(_mm256_set1_epi64x(min), value),
                                         _mm256_cmpgt_epi64(value, _mm256_set1_epi64x(max)));
    if (_mm256_movemask_pd(_mm256_castsi256_pd(_mm256_or_si256(overflow, outside)))) break;
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(out.data() + i), value);
  }
  return i;
}
}
