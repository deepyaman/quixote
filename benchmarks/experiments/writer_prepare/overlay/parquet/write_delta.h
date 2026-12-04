// SPDX-License-Identifier: MIT
#pragma once
#include "write_metadata.h"

namespace quixote::detail::parquet_write {
// Native, possibly unaligned INT32/INT64 words, with nulls already removed.
void EncodeDelta(std::span<const std::byte> values, unsigned width, Bytes& output);
// Reject a nonshrinking first block before packing, then require the whole page
// to shrink. On false, output is scratch and must not be published.
bool TryEncodeDelta(std::span<const std::byte> values, unsigned width, Bytes& output);
}  // namespace quixote::detail::parquet_write
