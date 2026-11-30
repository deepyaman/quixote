// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <cstdint>
#include <span>

namespace quixote::detail {
// One row ID per key in [low, low + slots.size()). Holes contain UINT32_MAX.
void LookupJoinSlots(std::span<const uint32_t> slots, int64_t low,
                     std::span<const int64_t> keys, uint32_t* out);

#if defined(QUIXOTE_HAS_JOIN_AVX2)
void LookupJoinSlotsAvx2(std::span<const uint32_t> slots, int64_t low,
                         std::span<const int64_t> keys, uint32_t* out);
#endif
}
