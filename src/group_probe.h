// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <cstddef>
#include <cstdint>

namespace quixote::detail {
// Replace each hash with the one-based dense ID in its initial probe slot.
// Callers check the key and validity before accepting the candidate.
void ProbeGroupSlots(const uint32_t* slots, uint32_t mask, uint32_t* hashes, size_t count);
}
