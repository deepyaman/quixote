// SPDX-License-Identifier: MIT
#pragma once
#include <atomic>
#include <arrow/io/interfaces.h>
#include <arrow/util/future.h>

namespace probe {
struct ReadAdviceCounts {
  std::atomic<uint64_t> calls{0}, ranges{0}, bytes{0}, forwarded{0}, errors{0};
};

// Diagnostic only: both modes retain the underlying file's async read executor.
class ReadAdviceFile final : public arrow::io::RandomAccessFile {
 public:
  ReadAdviceFile(std::shared_ptr<arrow::io::RandomAccessFile> file, bool enabled,
                std::shared_ptr<ReadAdviceCounts> counts)
      : file_(std::move(file)), enabled_(enabled), counts_(std::move(counts)) {}
  arrow::Status Close() override { return file_->Close(); }
  bool closed() const override { return file_->closed(); }
  arrow::Result<int64_t> Tell() const override { return file_->Tell(); }
  arrow::Status Seek(int64_t offset) override { return file_->Seek(offset); }
  arrow::Result<int64_t> GetSize() override { return file_->GetSize(); }
  arrow::Result<int64_t> Read(int64_t n, void* out) override { return file_->Read(n, out); }
  arrow::Result<std::shared_ptr<arrow::Buffer>> Read(int64_t n) override { return file_->Read(n); }
  arrow::Result<int64_t> ReadAt(int64_t offset, int64_t n, bool short_read, void* out) override {
    return file_->ReadAt(offset, n, short_read, out);
  }
  arrow::Result<int64_t> ReadAt(int64_t offset, int64_t n, void* out) override {
    return file_->ReadAt(offset, n, out);
  }
  arrow::Result<std::shared_ptr<arrow::Buffer>> ReadAt(int64_t offset, int64_t n,
                                                   bool short_read) override {
    return file_->ReadAt(offset, n, short_read);
  }
  arrow::Result<std::shared_ptr<arrow::Buffer>> ReadAt(int64_t offset, int64_t n) override {
    return file_->ReadAt(offset, n);
  }
  arrow::Future<std::shared_ptr<arrow::Buffer>> ReadAsync(const arrow::io::IOContext& io,
      int64_t offset, int64_t n, bool short_read) override {
    return file_->ReadAsync(io, offset, n, short_read);
  }
  arrow::Future<std::shared_ptr<arrow::Buffer>> ReadAsync(const arrow::io::IOContext& io,
      int64_t offset, int64_t n) override {
    return file_->ReadAsync(io, offset, n);
  }
  arrow::Status WillNeed(const std::vector<arrow::io::ReadRange>& ranges) override {
    counts_->calls.fetch_add(1, std::memory_order_relaxed);
    counts_->ranges.fetch_add(ranges.size(), std::memory_order_relaxed);
    uint64_t bytes = 0;
    for (const auto& range : ranges) bytes += range.length;
    counts_->bytes.fetch_add(bytes, std::memory_order_relaxed);
    if (!enabled_) return arrow::Status::OK();
    counts_->forwarded.fetch_add(1, std::memory_order_relaxed);
    auto status = file_->WillNeed(ranges);
    if (!status.ok()) counts_->errors.fetch_add(1, std::memory_order_relaxed);
    return status;
  }
 private:
  std::shared_ptr<arrow::io::RandomAccessFile> file_;
  bool enabled_;
  std::shared_ptr<ReadAdviceCounts> counts_;
};
}  // namespace probe
