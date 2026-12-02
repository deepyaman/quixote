// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "utf8.h"
#include "vendor/arrow/bit_util.h"

namespace quixote::detail {
// The calling batch owns the buffers. Physical offsets may be unaligned.
class StringColumnView {
 public:
  explicit StringColumnView(const Column& column)
      : offset_(column.offset), width_(column.offset_width), offsets_(column.offsets.data()),
        bytes_(reinterpret_cast<const char*>(column.values.data())),
        validity_(column.validity.size() ? reinterpret_cast<const uint8_t*>(column.validity.data()) : nullptr) {}

  StringValue Get(size_t row) const {
    const auto index = offset_ + row;
    if (validity_ && !bits::GetBit(validity_, index)) return {};
    const auto start = StringOffset(offsets_, index, width_);
    const auto end = StringOffset(offsets_, index + 1, width_);
    if (start == end) return std::string_view{};
    return std::string_view(bytes_ + start, end - start);
  }

 private:
  uint64_t offset_;
  uint8_t width_;
  const std::byte* offsets_;
  const char* bytes_;
  const uint8_t* validity_;
};
}  // namespace quixote::detail
