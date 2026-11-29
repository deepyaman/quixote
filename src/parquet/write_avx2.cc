// SPDX-License-Identifier: Apache-2.0
#include "pack_valid.h"
#include "write_delta.h"
#include <immintrin.h>
#include <limits>

namespace quixote::detail::parquet_write {
namespace {
inline void StoreFour(const std::byte* values, unsigned mask, std::byte* output) {
  if (mask == 15) {
    std::memcpy(output, values, 32);
  } else if (mask) {
    const auto data = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(values));
    const auto order = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(permutations.words[mask].data()));
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(output), _mm256_permutevar8x32_epi32(data, order));
  }
}
template<class Word> Word Load(const std::byte* bytes) {
  Word value;
  std::memcpy(&value, bytes, sizeof(value));
  return value;
}
}

std::size_t PackFourNative(const std::byte* values, const uint8_t* validity,
    std::size_t offset, std::size_t length, std::byte* output, uint8_t* levels,
    std::size_t level_offset) {
  return PackFour<StoreFour>(values, validity, offset, length, output, levels, level_offset);
}
SelectedValues SelectFourNative(const std::byte* values, const uint8_t* validity,
    std::size_t offset, std::size_t length, std::byte* output, std::size_t capacity) {
  return SelectValuesFour<StoreFour>(values, validity, offset, length, output, capacity);
}

// Input and the encoder's local scratch are disjoint. Explicit non-aliasing
// lets the compiler vectorize these fixed-size reductions without alias checks.
template<unsigned Count, class Word>
std::make_signed_t<Word> DifferenceBlock(const std::byte* __restrict previous,
                                       Word* __restrict deltas) {
  using Signed = std::make_signed_t<Word>;
  Signed minimum = std::numeric_limits<Signed>::max();
  for (unsigned i = 0; i < Count; ++i) {
    deltas[i] = Load<Word>(previous + (i + 1) * sizeof(Word)) -
                Load<Word>(previous + i * sizeof(Word));
    minimum = std::min(minimum, std::bit_cast<Signed>(deltas[i]));
  }
  return minimum;
}
template<unsigned Count, class Word>
Word ResidualBlock(Word* data, Word minimum) {
  Word maximum = 0;
  for (unsigned i = 0; i < Count; ++i) { data[i] -= minimum; maximum |= data[i]; }
  return maximum;
}

template int32_t DifferenceBlock<128>(const std::byte*, uint32_t*);
template int64_t DifferenceBlock<256>(const std::byte*, uint64_t*);
template uint32_t ResidualBlock<32>(uint32_t*, uint32_t);
template uint64_t ResidualBlock<64>(uint64_t*, uint64_t);
}  // namespace quixote::detail::parquet_write
