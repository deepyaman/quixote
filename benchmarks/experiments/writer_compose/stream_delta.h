// SPDX-License-Identifier: MIT
#pragma once
#include <cstddef>
#include <memory_resource>
#include <span>
#include <vector>

namespace quixote::detail::parquet_write {
// Native, possibly unaligned INT32/INT64 words, with nulls already removed.
// Input must not alias output. The caller owns the output's memory resource.
void EncodeDelta(std::span<const std::byte> values, unsigned width,
                 std::pmr::vector<std::byte>& output);
// Reject a non-shrinking first block without allocating. False leaves scratch
// output unspecified; true produces a complete encoding smaller than the input.
bool TryEncodeDelta(std::span<const std::byte> values, unsigned width,
                    std::pmr::vector<std::byte>& output);
// Read exactly the requested native integer bytes in order. The producer and
// output are disjoint; a rejected trial may leave the producer partly consumed.
using DeltaRead = void (*)(void*, std::span<std::byte>);
bool TryEncodeDelta(std::size_t count, unsigned width, void* context, DeltaRead read,
                    std::pmr::vector<std::byte>& output);
}  // namespace quixote::detail::parquet_write
