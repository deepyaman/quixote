// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <cstddef>
#include <cstdint>
#include <span>

namespace quixote::detail::parquet_scan {
bool DictionaryIdsValidAvx2(std::span<const uint32_t> ids, uint32_t size) noexcept;
void UnpackIndicesAvx2(const uint8_t* input, uint32_t* output, size_t groups, unsigned width);
void GatherAvx2(const std::byte* dictionary, const uint32_t* indices, std::byte* output,
                size_t count, unsigned width);
}
