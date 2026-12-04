// SPDX-License-Identifier: MIT
#pragma once
#include <cstddef>
#include <cstdint>
#include <span>

namespace quixote::detail {
// Output is separate from the inputs and holds capacity words. Only the
// returned prefix is defined. tile_rows is in [1, 65536]; scratch covers
// ceil(min(rows, tile_rows) / 64) predicate-mask words. Inputs may alias.
uint64_t AddTiledMasksInt64(const std::byte* predicate, const std::byte* left,
    const std::byte* right, uint64_t rows, int64_t literal, bool less,
    uint64_t capacity, uint64_t tile_rows, std::span<uint64_t> scratch,
    std::byte* output);
}
