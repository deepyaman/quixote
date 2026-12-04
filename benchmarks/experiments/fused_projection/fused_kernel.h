// SPDX-License-Identifier: MIT
#pragma once
#include <cstddef>
#include <cstdint>

namespace quixote::detail {
uint64_t CountInt64(const std::byte*, uint64_t rows, int64_t value, bool less) noexcept;
// Inputs may alias and be unaligned. Output is separate and its capacity covers
// all matches. Only the returned prefix is defined; no write may exceed capacity.
// Addition wraps modulo 2^64.
uint64_t FilterAddInt64(const std::byte* predicate, const std::byte* left,
    const std::byte* right, uint64_t rows, int64_t value, bool less, uint64_t capacity,
    std::byte* output) noexcept;
}
