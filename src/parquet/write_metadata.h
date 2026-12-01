// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <algorithm>
#include <cstring>
#include <limits>
#include <memory_resource>
#include <span>
#include <utility>
#include <vector>
#include "quixote/error.h"
#include "quixote/parquet.h"

namespace quixote::detail::parquet_write {
using Bytes = std::pmr::vector<std::byte>;
// Completed wire bytes move to I/O; only the initialized prefix is published.
class ByteBuffer {
 public:
  explicit ByteBuffer(std::pmr::memory_resource* resource) : resource_(resource) {}
  ByteBuffer(const ByteBuffer&) = delete;
  ByteBuffer& operator=(const ByteBuffer&) = delete;
  ByteBuffer(ByteBuffer&& other) noexcept
      : resource_(other.resource_), data_(std::exchange(other.data_, nullptr)),
        size_(std::exchange(other.size_, 0)), capacity_(std::exchange(other.capacity_, 0)) {}
  ~ByteBuffer() {
    if (data_) resource_->deallocate(data_, capacity_, alignof(std::byte));
  }
  std::size_t size() const { return size_; }
  std::span<const std::byte> view() const { return {data_, size_}; }
  // The source is disjoint from this buffer, including across growth.
  void Append(std::span<const std::byte> data) {
    if (data.empty()) return;
    constexpr auto maximum = std::size_t(std::numeric_limits<std::ptrdiff_t>::max());
    if (data.size() > maximum - size_)
      throw EngineError(ErrorCode::ResourceLimit, "Parquet byte buffer exceeds size limit");
    const auto required = size_ + data.size();
    if (required > capacity_) {
      const auto capacity = size_ + std::min(std::max(size_, data.size()), maximum - size_);
      auto* grown = static_cast<std::byte*>(resource_->allocate(capacity, alignof(std::byte)));
      if (size_) std::memcpy(grown, data_, size_);
      if (data_) resource_->deallocate(data_, capacity_, alignof(std::byte));
      data_ = grown; capacity_ = capacity;
    }
    std::memcpy(data_ + size_, data.data(), data.size());
    size_ = required;
  }
  void Push(std::byte value) { Append({&value, 1}); }
 private:
  std::pmr::memory_resource* resource_;
  std::byte* data_ = nullptr;
  std::size_t size_ = 0, capacity_ = 0;
};
enum ValueEncoding : uint8_t { Plain = 1, Delta = 2, Dictionary = 4, DeltaLength = 8, DeltaBytes = 16, ByteStreamSplit = 32 };
struct ColumnSummary {
  int64_t offset, compressed = 0, uncompressed = 0;
  uint8_t encodings = Plain;
  int64_t dictionary_bytes = 0;
  int64_t null_count = 0;
  int64_t byte_array_data_bytes = 0;
  std::pmr::string lower, upper;
  int64_t nan_count = 0;
};
void AppendDictionaryHeader(ByteBuffer&, int32_t entries, int32_t raw_size, int32_t encoded_size);
void AppendPageHeader(ByteBuffer&, int32_t rows, int32_t nulls, int32_t levels,
    int32_t raw_values, int32_t encoded_values, bool compressed, ValueEncoding);
void AppendFooter(ByteBuffer&, const Schema&, ParquetCompression,
    std::span<const int64_t> rows, std::span<const ColumnSummary> columns);
}  // namespace quixote::detail::parquet_write
