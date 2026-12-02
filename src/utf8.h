// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "batch.h"
#include <cstring>
#include <limits>
#include <optional>
#include <string_view>

namespace quixote::detail {
template<class Offset>
inline Offset LoadOffset(const std::byte* offsets, uint64_t index) {
  Offset result;
  std::memcpy(&result, offsets + index * sizeof(result), sizeof(result));
  return result;
}
inline int64_t StringOffset(const std::byte* offsets, uint64_t index, uint8_t width) {
  return width == 8 ? LoadOffset<int64_t>(offsets, index) : LoadOffset<int32_t>(offsets, index);
}
inline int64_t StringOffset(const Column& column, uint64_t index) {
  return StringOffset(column.offsets.data(), index, column.offset_width);
}
using StringValue = std::optional<std::string_view>;
inline StringValue StringAt(const Column& column, uint64_t row) {
  const auto index = column.offset + row;
  if (column.validity.size() && !(uint8_t(column.validity.data()[index / 8]) & (1u << (index % 8))))
    return std::nullopt;
  const auto start = StringOffset(column, index);
  const auto length = StringOffset(column, index + 1) - start;
  if (!length) return std::string_view{};
  return std::string_view(reinterpret_cast<const char*>(column.values.data()) + start, length);
}
template <class Offset, typename Get>
Column MakeStringsWithOffsets(const std::shared_ptr<QueryBudget>& budget, size_t rows, Get get) {
  auto offsets = MutableBuffer::Allocate(budget, CheckedSize(rows + 1, sizeof(Offset)));
  auto* ends = reinterpret_cast<Offset*>(offsets.data());
  ends[0] = 0;
  bool nullable = false;
  for (size_t i = 0; i < rows; ++i) {
    auto value = get(i);
    nullable |= !value;
    auto size = value ? value->size() : 0;
    if (size > static_cast<size_t>(std::numeric_limits<Offset>::max() - ends[i]))
      throw EngineError(ErrorCode::ResourceLimit, sizeof(Offset) == 4 ? "byte data exceeds 32-bit offsets" : "byte data exceeds 64-bit offsets");
    ends[i+1] = ends[i] + size;
  }
  auto values = MutableBuffer::Allocate(budget, ends[rows]);
  MutableBuffer validity;
  if (nullable) {
    validity = MutableBuffer::Allocate(budget, (rows + 7) / 8);
    std::memset(validity.data(), 0, validity.size());
  }
  for (size_t i = 0; i < rows; ++i) {
    auto value = get(i);
    if (!value) continue;
    if (nullable) validity.data()[i/8] |= std::byte(1u << (i%8));
    if (!value->empty()) std::memcpy(values.data() + ends[i], value->data(), value->size());
  }
  return {std::move(values).Freeze(), std::move(validity).Freeze(), 0, 0, std::move(offsets).Freeze(), sizeof(Offset)};
}
template <typename Get>
Column MakeStrings(const std::shared_ptr<QueryBudget>& budget, size_t rows, uint8_t width, Get get) {
  return width == 8 ? MakeStringsWithOffsets<int64_t>(budget, rows, get)
                    : MakeStringsWithOffsets<int32_t>(budget, rows, get);
}
}
