// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "utf8.h"
#include "vendor/arrow/bit_util.h"

namespace quixote::detail {
// The calling batch owns the buffers. Physical offsets may be unaligned.
class StringColumnView {
 public:
  explicit StringColumnView(const Column& column)
      : offset_(column.offset), offsets_(column.offsets.data()),
        bytes_(reinterpret_cast<const char*>(column.values.data())),
        validity_(column.validity.size() ? reinterpret_cast<const uint8_t*>(column.validity.data()) : nullptr) {}

  StringValue Get(size_t row) const {
    const auto index = offset_ + row;
    if (validity_ && !bits::GetBit(validity_, index)) return {};
    int32_t ends[2];
    std::memcpy(ends, offsets_ + index * sizeof(int32_t), sizeof(ends));
    if (ends[0] == ends[1]) return std::string_view{};
    return std::string_view(bytes_ + ends[0], ends[1] - ends[0]);
  }

 private:
  uint64_t offset_;
  const std::byte* offsets_;
  const char* bytes_;
  const uint8_t* validity_;
};
}  // namespace quixote::detail
