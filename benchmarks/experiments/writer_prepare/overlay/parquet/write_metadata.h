// SPDX-License-Identifier: MIT
#pragma once
#include <cstring>
#include <memory_resource>
#include <span>
#include <vector>
#include "quixote/parquet.h"

namespace quixote::detail::parquet_write {
using Bytes = std::pmr::vector<std::byte>;
inline void Append(Bytes& bytes, std::span<const std::byte> data) {
  const auto begin = bytes.size();
  bytes.resize(begin + data.size());
  if (!data.empty()) std::memcpy(bytes.data() + begin, data.data(), data.size());
}
enum ValueEncoding : uint8_t { Plain = 1, Delta = 2 };
struct ColumnSummary {
  int64_t offset, compressed = 0, uncompressed = 0;
  uint8_t encodings = Plain;
};
void AppendPageHeader(Bytes&, int32_t rows, int32_t nulls, int32_t levels,
    int32_t raw_values, int32_t encoded_values, bool compressed, ValueEncoding);
void AppendFooter(Bytes&, const Schema&, ParquetCompression,
    std::span<const int64_t> rows, std::span<const ColumnSummary> columns);
}  // namespace quixote::detail::parquet_write
