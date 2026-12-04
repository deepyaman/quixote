// SPDX-License-Identifier: MIT
#pragma once
#include <cstddef>
#include <cstdint>

namespace quixote::detail {
struct BoundPlan;
struct Accumulator;
bool SupportsMaskedReduction(const BoundPlan&) noexcept;
// Inputs may alias and be unaligned. Predicates compare signed int64 values;
// payload addition and reduction wrap modulo 2^64. No storage is allocated.
Accumulator FilterSumInt64(const std::byte* predicate, const std::byte* left,
    const std::byte* right, uint64_t rows, int64_t value, bool less) noexcept;
}
