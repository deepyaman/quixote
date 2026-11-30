// SPDX-License-Identifier: Apache-2.0
#include "runtime_filter.h"
#include <immintrin.h>

namespace quixote::detail {
uint64_t RuntimeMaskAvx2(const RuntimeFilter& f, const std::byte* p, unsigned width, unsigned count) {
  const auto low = _mm256_set1_epi64x(f.low), high = _mm256_set1_epi64x(f.high);
  const auto ones = _mm256_set1_epi64x(-1);
  unsigned i = 0;
  uint64_t result = 0;
  for (; i + 4 <= count; i += 4, p += 4 * width) {
    const auto key = width == 8 ? _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p)) :
        _mm256_cvtepi32_epi64(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p)));
    auto match = _mm256_andnot_si256(_mm256_or_si256(_mm256_cmpgt_epi64(low, key),
                                                     _mm256_cmpgt_epi64(key, high)), ones);
    if (!f.words().empty()) {
      auto x = _mm256_sub_epi64(key, low);
      if (!f.dense()) {
        x = _mm256_mul_epu32(_mm256_xor_si256(x, _mm256_srli_epi64(x, 32)), _mm256_set1_epi64x(0x9e3779b1));
        x = _mm256_xor_si256(x, _mm256_srli_epi64(x, 31));
      }
      const auto idx = _mm256_and_si256(f.dense() ? _mm256_srli_epi64(x, 6) : _mm256_srli_epi64(x, 12),
                                        _mm256_set1_epi64x(f.words().size() - 1));
      const auto words = _mm256_i64gather_epi64(reinterpret_cast<const long long*>(f.words().data()), idx, 8);
      auto bit = [](__m256i v) {
        return _mm256_sllv_epi64(_mm256_set1_epi64x(1), _mm256_and_si256(v, _mm256_set1_epi64x(63)));
      };
      const auto bits = f.dense() ? bit(x) : _mm256_or_si256(bit(x), bit(_mm256_srli_epi64(x, 6)));
      match = _mm256_and_si256(match, _mm256_cmpeq_epi64(_mm256_and_si256(words, bits), bits));
    }
    result |= uint64_t(_mm256_movemask_pd(_mm256_castsi256_pd(match))) << i;
  }
  return i == count ? result : result | (RuntimeMaskScalar(f, p, width, count - i) << i);
}
}  // namespace quixote::detail
