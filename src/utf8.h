// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "batch.h"
#include <cstring>
#include <optional>
#include <string_view>

namespace quixote::detail {
inline int32_t StringOffset(const Buffer& offsets, uint64_t index) {
  int32_t result;
  std::memcpy(&result, offsets.data() + index * sizeof(result), sizeof(result));
  return result;
}
using StringValue = std::optional<std::string_view>;
inline StringValue StringAt(const Column& column, uint64_t row) {
  const auto index = column.offset + row;
  if (column.validity.size() && !(uint8_t(column.validity.data()[index / 8]) & (1u << (index % 8))))
    return std::nullopt;
  const auto start = StringOffset(column.offsets, index);
  const auto length = StringOffset(column.offsets, index + 1) - start;
  if (!length) return std::string_view{};
  return std::string_view(reinterpret_cast<const char*>(column.values.data()) + start, length);
}
template <typename Get>
Column MakeStrings(const std::shared_ptr<QueryBudget>& budget, size_t rows, Get get) {
  auto offsets = MutableBuffer::Allocate(budget, CheckedSize(rows + 1, sizeof(int32_t)));
  auto* ends = reinterpret_cast<int32_t*>(offsets.data());
  ends[0] = 0;
  bool nullable = false;
  for (size_t i = 0; i < rows; ++i) {
    auto value = get(i);
    nullable |= !value;
    auto size = value ? value->size() : 0;
    if (size > size_t(INT32_MAX - ends[i]))
      throw EngineError(ErrorCode::ResourceLimit, "UTF-8 data exceeds 32-bit offsets");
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
  return {std::move(values).Freeze(), std::move(validity).Freeze(), 0, 0, std::move(offsets).Freeze()};
}
}
