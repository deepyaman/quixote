// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <optional>
#include "quixote/query.h"

namespace quixote {
// Reads local-file metadata now; data reads/decode run when the query executes.
// The file must remain unchanged for the lifetime of queries derived from it.
// Column names define output order. Omit columns to select all fields;
// an empty vector preserves rows without reading value columns.
QUIXOTE_EXPORT Query ScanParquet(const Session& session, const std::string& path,
    std::optional<std::vector<std::string>> columns = std::nullopt);
// Scan a nonempty list in path order. Selected fields match by name and type.
QUIXOTE_EXPORT Query ScanParquet(const Session& session, const std::vector<std::string>& paths,
    std::optional<std::vector<std::string>> columns = std::nullopt);
enum class ParquetCompression { Uncompressed, Zstd, Snappy, Lz4Raw, Gzip };
struct ParquetWriteOptions {
  ParquetCompression compression = ParquetCompression::Zstd;
  uint32_t row_group_rows = 131072;
  uint32_t page_rows = 8192;
  bool overwrite = false;
};
QUIXOTE_EXPORT void WriteParquet(const Query&, const std::string& path,
    ParquetWriteOptions = {}, ExecutionOptions = {});
QUIXOTE_EXPORT QueryProfile WriteParquetWithProfile(const Query&, const std::string& path,
    ParquetWriteOptions = {}, ExecutionOptions = {});
}  // namespace quixote
