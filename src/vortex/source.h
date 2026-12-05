// SPDX-License-Identifier: MIT
#pragma once
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "quixote/batch.h"
#include "vortex/ffi.h"

namespace quixote::detail::vortex {
// One local Vortex file: its schema and exact row count, read at open.
class FileSource {
 public:
  static FileSource Open(const SessionHandle& session, const std::string& path);
  const Schema& schema() const noexcept { return schema_; }
  uint64_t rows() const noexcept { return rows_; }
  const std::string& path() const noexcept { return path_; }
  const vx_data_source* get() const noexcept { return source_.get(); }

 private:
  FileSource(DataSourceHandle source, std::string path, Schema schema, uint64_t rows);
  DataSourceHandle source_;
  std::string path_;
  Schema schema_;
  uint64_t rows_ = 0;
};

// Reads rows [begin, end) of selected columns, in file order, as engine batches.
// An empty column list yields zero-column batches that carry row counts.
class RangeReader {
 public:
  RangeReader(const SessionHandle& session, const FileSource& source,
              std::span<const std::string> columns, uint64_t begin, uint64_t end);
  RangeReader(RangeReader&&) noexcept;
  RangeReader& operator=(RangeReader&&) noexcept;
  ~RangeReader();
  std::optional<Batch> Next();

 private:
  std::string path_;
  ArrowArrayStream stream_{};
  ArrowSchema schema_{};
};
}  // namespace quixote::detail::vortex
