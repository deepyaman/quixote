// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "expression.h"
#include <cstring>

namespace quixote::detail {
// Physical decimal lanes may be unaligned. Width zero broadcasts a literal.
struct DecimalLanes {
  const std::byte* data;
  unsigned width;
  int64_t literal;
  bool Get(size_t row, int64_t& result) const {
    switch (width) {
      case 0: result = literal; break;
      case 4: {
        int32_t v;
        std::memcpy(&v, data + row * 4, 4);
        result = v;
        break;
      }
      case 8: std::memcpy(&result, data + row * 8, 8); break;
      default: {
        Int128 v;
        std::memcpy(&v, data + row * 16, 16);
        if (v < INT64_MIN || v > INT64_MAX) return false;
        result = static_cast<int64_t>(v);
      }
    }
    return true;
  }
};

size_t DecimalLanesAvx2(Op, DecimalLanes, DecimalLanes, int64_t min, int64_t max,
                        std::span<int64_t> out);
}
