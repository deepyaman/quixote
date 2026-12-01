// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <cstdint>

namespace quixote {
struct MemoryStats {
  uint64_t active_reserved_bytes = 0;
  uint64_t working_live_bytes = 0;
  uint64_t held_bytes = 0;
  uint64_t imported_logical_bytes = 0;
  uint64_t metadata_logical_bytes = 0;
  uint64_t peak_working_bytes = 0;
  uint64_t peak_reserved_bytes = 0;
  uint64_t peak_held_bytes = 0;
  uint64_t spilled_bytes = 0;
  uint64_t peak_spilled_bytes = 0;
  uint64_t total_spilled_bytes = 0;
};
}  // namespace quixote
