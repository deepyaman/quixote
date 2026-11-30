// SPDX-License-Identifier: Apache-2.0
#include "string_ops.h"
#include "string_search_block.h"
#include <bit>
#include <immintrin.h>

namespace quixote::detail {
size_t FindByteAvx2(std::string_view text, char byte) {
  const auto needle = _mm256_set1_epi8(byte);
  size_t i = 0;
  for (; text.size() - i >= 32; i += 32) {
    const auto block = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(text.data() + i));
    const auto mask = static_cast<unsigned>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(needle, block)));
    if (mask) return i + std::countr_zero(mask);
  }
  return i + FindByteScalar(text.substr(i), byte);
}

size_t FindLiteralAvx2(std::string_view text, std::string_view needle) {
  if (needle.empty()) return 0;
  const auto first = _mm256_set1_epi8(needle.front());
  const auto last = _mm256_set1_epi8(needle.back());
  return FindLiteralBlocks<32>(text, needle, [&](const char* a, const char* b) {
    const auto x = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(a));
    const auto y = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b));
    return _mm256_movemask_epi8(_mm256_and_si256(_mm256_cmpeq_epi8(x, first),
                                                 _mm256_cmpeq_epi8(y, last)));
  });
}
}
