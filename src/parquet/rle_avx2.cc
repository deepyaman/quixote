// SPDX-License-Identifier: Apache-2.0
#include "rle_avx2.h"
#include "rle_unpack.h"
#include <cstring>
#include <immintrin.h>

namespace quixote::detail::parquet_scan {
template<unsigned Width>
static void UnpackNarrow(const uint8_t* data, uint32_t* output, size_t groups) {
  using Lanes = PackedIndexLanes<Width>;
  const auto shuffle = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(Lanes::bytes.data()));
  const auto shifts = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(Lanes::shifts.data()));
  const auto mask = _mm256_set1_epi32((1 << Width) - 1);
  for (size_t i = 0; i < groups; ++i) {
    const auto input = Lanes::template Load<__m128i>(data + i * Width, groups - i);
    const auto words = _mm256_shuffle_epi8(_mm256_broadcastsi128_si256(input), shuffle);
    const auto indices = _mm256_and_si256(_mm256_srlv_epi32(words, shifts), mask);
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(output + i * 8), indices);
  }
}
void UnpackIndicesAvx2(const uint8_t* input, uint32_t* output, size_t groups, unsigned width) {
  switch (width) {
    case 4: return UnpackNarrow<4>(input, output, groups);
    case 6: return UnpackNarrow<6>(input, output, groups);
    case 12: return UnpackNarrow<12>(input, output, groups);
  }
  for (size_t i = 0; i < groups; ++i) {
    const auto* block = reinterpret_cast<const __m128i*>(input + width * i);
    const auto lanes = width == 8 ? _mm256_cvtepu8_epi32(_mm_loadl_epi64(block))
                                  : _mm256_cvtepu16_epi32(_mm_loadu_si128(block));
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(output + i * 8), lanes);
  }
}

void GatherAvx2(const std::byte* dictionary, const uint32_t* indices, std::byte* output,
                size_t count, unsigned width) {
  size_t i = 0;
  // Dictionary lengths are positive signed 32-bit Parquet page counts.
  if (width == 4) {
    for (; i + 8 <= count; i += 8) {
      const auto index = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(indices + i));
      const auto values = _mm256_i32gather_epi32(reinterpret_cast<const int*>(dictionary), index, 4);
      _mm256_storeu_si256(reinterpret_cast<__m256i*>(output + 4 * i), values);
    }
  } else {
    for (; i + 4 <= count; i += 4) {
      const auto index = _mm_loadu_si128(reinterpret_cast<const __m128i*>(indices + i));
      const auto values = _mm256_i32gather_epi64(reinterpret_cast<const long long*>(dictionary), index, 8);
      _mm256_storeu_si256(reinterpret_cast<__m256i*>(output + 8 * i), values);
    }
  }
  for (; i < count; ++i)
    std::memcpy(output + i * width, dictionary + size_t(indices[i]) * width, width);
}
}
