// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <cstddef>
#include <cstdint>

namespace quixote::detail {
// Null keys are staged as zero, whose hash is also zero.
void HashGroupKeys(const int64_t* values, size_t count, uint32_t* hashes);

// Arrow Hashing32::HashIntImp keeps the high product bits before byte swapping.
inline uint32_t HashNumericGroupKey(int64_t value, bool valid) {
  return valid ? static_cast<uint32_t>(__builtin_bswap64(
                     static_cast<uint64_t>(value) * 11400714785074694791ULL)) : 0;
}
}
