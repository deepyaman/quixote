// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <cstddef>
#include <cstdint>
#include <span>

namespace quixote::detail {
// Values start at row zero of this invocation. Bitmap offsets are independent.
struct RangeColumn {
  const std::byte* data;
  const uint8_t* validity;
  uint64_t offset;
  unsigned width;
  int64_t lower, upper;
};

uint64_t SelectInt64(const std::byte*, uint64_t count, int64_t value, bool less,
                     std::byte* output, const uint8_t* validity, uint64_t offset);

// Each bound fits the signed physical width. Bits above count are always zero.
uint64_t RangeMask(const RangeColumn&, uint64_t row, unsigned count) noexcept;
uint64_t SelectRanges(std::span<const RangeColumn>, uint64_t count, std::byte* output) noexcept;

// Compare or look up at most 64 consecutive lanes. Validated dictionary IDs
// index the supplied bitset. UINT32_MAX denotes null and never matches.
uint64_t PairMask(const std::byte*, const std::byte*, unsigned width, unsigned count, bool less) noexcept;
uint64_t DictionaryMask(const std::byte* ids, unsigned count, std::span<const uint32_t> members) noexcept;
uint64_t ValidityMask(const uint8_t*, uint64_t offset, unsigned count) noexcept;

// Multiply four pairs with exact signed 64-bit products when both operands fit
// signed 32 bits. Return false if the caller needs full decimal arithmetic.
bool NarrowProducts(const std::byte* a, unsigned a_width, const std::byte* b, unsigned b_width,
                    bool subtract, int32_t constant, int64_t* products) noexcept;
}
