// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <filesystem>

#include "batch.h"

namespace quixote::detail {

// Keep the directory open so all runs use the same directory object.
class SpillDirectory {
 public:
  explicit SpillDirectory(const std::filesystem::path& path);
  ~SpillDirectory();
  SpillDirectory(const SpillDirectory&) = delete;
  int Create() const;
 private:
  int fd_ = -1;
};

// Anonymous regular file. A run owns its descriptor and live disk charge.
class SpillFile {
 public:
  explicit SpillFile(std::shared_ptr<MemoryLedger> ledger);
  SpillFile(SpillFile&& other) noexcept;
  ~SpillFile();
  SpillFile(const SpillFile&) = delete;
  uint64_t size() const { return size_; }
  void Append(std::span<const std::byte> bytes);
  void Read(uint64_t offset, std::span<std::byte> bytes) const;
 private:
  friend class SpillWriter;
  void Discard() noexcept;
  std::shared_ptr<MemoryLedger> ledger_;
  int fd_;
  struct ProfileSlot* profile_;
  uint64_t size_ = 0;
};

// Frames are private to a query. The caller supplies its bound schema on read.
// Each frame normalizes slices and checksums the row count, lengths and data.
class SpillWriter {
 public:
  static void Write(SpillFile& file, const Batch& batch, const std::shared_ptr<QueryBudget>& budget);
};

class SpillReader {
 public:
  std::optional<Batch> Next(const SpillFile& file, const Schema& schema,
                            const std::shared_ptr<QueryBudget>& budget);
 private:
  uint64_t offset_ = 0;
};

}  // namespace quixote::detail
