// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <algorithm>
#include <cstring>
#include <limits>
#include <memory>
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
    if (required > capacity_) Reserve(size_ + std::min(std::max(size_, data.size()), maximum - size_));
    std::memcpy(data_ + size_, data.data(), data.size());
    size_ = required;
  }
  void Reserve(size_t capacity) {
    if (capacity <= capacity_) return;
    auto* grown = static_cast<std::byte*>(resource_->allocate(capacity, alignof(std::byte)));
    if (size_) std::memcpy(grown, data_, size_);
    if (data_) resource_->deallocate(data_, capacity_, alignof(std::byte));
    data_ = grown;
    capacity_ = capacity;
  }
  void Push(std::byte value) { Append({&value, 1}); }
 private:
  std::pmr::memory_resource* resource_;
  std::byte* data_ = nullptr;
  std::size_t size_ = 0, capacity_ = 0;
};
enum ValueEncoding : uint8_t { Plain = 1, Delta = 2, Dictionary = 4, DeltaLength = 8, DeltaBytes = 16, ByteStreamSplit = 32 };
struct PageSummary {
  int64_t first_row;
  int32_t size = 0, nulls = 0;
  bool all_null = false;
  uint16_t lower_size = 0, upper_size = 0;
  size_t start = 0;
  std::string_view Lower(std::string_view bounds) const { return bounds.substr(start, lower_size); }
  std::string_view Upper(std::string_view bounds) const { return bounds.substr(start + lower_size, upper_size); }
};
struct ChunkBounds {
  std::pmr::string lower, upper;
  explicit ChunkBounds(std::pmr::memory_resource* resource) : lower(resource), upper(resource) {}
};
struct ColumnSummary {
  int64_t offset, compressed = 0, uncompressed = 0;
  uint8_t encodings = Plain;
  int64_t dictionary_bytes = 0;
  int64_t null_count = 0;
  int64_t byte_array_data_bytes = 0;
  std::shared_ptr<ChunkBounds> bounds;
  int64_t nan_count = 0;
  int32_t locations_size = 0, bounds_size = 0;
  int64_t level_count = 0;
};
void AppendDictionaryHeader(ByteBuffer&, int32_t entries, int32_t raw_size, int32_t encoded_size);
void AppendPageHeader(ByteBuffer&, int32_t rows, int32_t nulls, int32_t levels,
    int32_t raw_values, int32_t encoded_values, bool compressed, ValueEncoding, int32_t repetitions = 0, int32_t row_count = -1);
int CompareBounds(Type, std::string_view, std::string_view);
void AppendIndexes(ByteBuffer&, Type, std::span<const PageSummary>, std::string_view values, bool bounds, ColumnSummary&);
void AppendFooter(ByteBuffer&, const Schema&, ParquetCompression,
    std::span<const int64_t> rows, std::span<const ColumnSummary> columns, int64_t index_offset = 0);
}  // namespace quixote::detail::parquet_write
