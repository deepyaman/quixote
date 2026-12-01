// SPDX-License-Identifier: Apache-2.0
#include "decimal_lanes.h"
#include <immintrin.h>

namespace quixote::detail {
namespace {
struct Avx2 {
  using U = uint64_t __attribute__((vector_size(32)));
  using S = int64_t __attribute__((vector_size(32)));
  template <int width>
  static U Load(DecimalLanes v, size_t row, U& invalid) {
    const unsigned bytes = width < 0 ? v.width : width;
    if (!bytes) return std::bit_cast<U>(_mm256_set1_epi64x(v.literal));
    const auto* data = v.data + row * bytes;
    if (bytes == 4) {
      const auto narrow = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data));
      return std::bit_cast<U>(_mm256_cvtepi32_epi64(narrow));
    }
    const auto* ptr = reinterpret_cast<const __m256i*>(data);
    const auto x = _mm256_loadu_si256(ptr);
    if (bytes == 8) return std::bit_cast<U>(x);
    const auto y = _mm256_loadu_si256(ptr + 1);
    const auto low = _mm256_permute4x64_epi64(_mm256_unpacklo_epi64(x, y), 0xd8);
    const auto high = _mm256_permute4x64_epi64(_mm256_unpackhi_epi64(x, y), 0xd8);
    invalid |= std::bit_cast<U>(std::bit_cast<S>(high) != (std::bit_cast<S>(low) >> 63));
    return std::bit_cast<U>(low);
  }
  static U Multiply32(U x, U y) {
    return std::bit_cast<U>(_mm256_mul_epi32(std::bit_cast<__m256i>(x), std::bit_cast<__m256i>(y)));
  }
  static bool AnyNegative(U x) {
    return _mm256_movemask_pd(std::bit_cast<__m256d>(x)) != 0;
  }
};
}

size_t DecimalLanesAvx2(Op op, DecimalLanes a, DecimalLanes b, int64_t min, int64_t max,
                        std::span<int64_t> out) {
  return DecimalBlocks<Avx2>::Apply(op, a, b, min, max, out);
}
}
