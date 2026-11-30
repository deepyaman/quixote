// SPDX-License-Identifier: Apache-2.0
#include "join_lookup.h"
#include "check.h"
#include <array>

using namespace quixote::detail;

int main() {
  const std::array<uint32_t, 5> slots{3, UINT32_MAX, 0, 99, 7};
  for (const int64_t low : {INT64_MIN, INT64_MAX - 4, int64_t(-2)}) {
    const std::array<int64_t, 9> keys{low, low + 1, low + 2, low + 3, low + 4,
                                      INT64_MIN, INT64_MAX, low + 3, low};
    for (size_t n = 0; n <= keys.size(); ++n) {
      std::array<uint32_t, 10> out{};
      LookupJoinSlots(slots, low, std::span(keys).first(n), out.data());
      for (size_t i = 0; i < n; ++i)
        CHECK(out[i] == (keys[i] >= low && keys[i] <= low + 4 ? slots[keys[i] - low] : UINT32_MAX));
      CHECK(out[n] == 0);
    }
  }
}
