// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <cstddef>
#include <cstdint>

namespace quixote::detail {
uint64_t SelectInt64Avx2(const std::byte* data, uint64_t count, int64_t value,
                       bool less, std::byte* output, const uint8_t* validity, uint64_t offset);
}
