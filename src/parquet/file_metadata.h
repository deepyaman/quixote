// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <optional>
#include "expression.h"

namespace quixote::detail::parquet_scan {
class File;
enum class Codec { Uncompressed, Zstd, Snappy, Lz4Raw, Gzip, Unsupported };
struct ValueEncoding { uint8_t bytes; bool big_endian; };
struct ColumnRange {
  int64_t offset, length, values;
  Codec codec;
  bool external, encrypted, supported_encoding;
  int64_t null_count = -1;
  std::optional<std::string> lower, upper;
  int64_t nan_count = -1;
  bool exact_bounds = false;
  int64_t uncompressed_bytes = -1, logical_string_bytes = -1;
  void Validate(int64_t rows, int64_t footer_start) const;
};
struct RowGroup {
  int64_t rows;
  uint64_t ordinal;
  std::vector<ColumnRange> columns;
  size_t file_index = 0;
};
struct FileLayout {
  Schema schema;
  std::vector<ValueEncoding> encodings;
  int64_t footer_start;
};
struct FileMetadata : FileLayout {
  std::vector<RowGroup> groups;
  uint32_t footer_bytes;
};
bool ContradictoryRanges(const ScanProjection&);
std::optional<std::pair<int64_t, int64_t>> IntegerBounds(const ColumnRange&, ValueEncoding);
bool MayMatch(const FileLayout&, const RowGroup&, std::span<const size_t> filters,
              std::span<const std::shared_ptr<const BoundExpr>> predicates);
FileMetadata ReadMetadata(const File&, const std::optional<std::vector<std::string>>& columns,
                          bool require_all = false);
}  // namespace quixote::detail::parquet_scan
