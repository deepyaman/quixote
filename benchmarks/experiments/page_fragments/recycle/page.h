// SPDX-License-Identifier: MIT
#pragma once
#include "memory.h"
#include <algorithm>

namespace quixote::detail::parquet_scan {
// Numeric page fields only; no statistics or public Parquet object model.
struct Page {
  Buffer data;
  Buffer continuation;
  int32_t type = 0, encoding = 0, num_values = 0, uncompressed_size = 0;
  int32_t definition_encoding = 0, num_rows = 0, num_nulls = 0;
  int32_t definition_bytes = 0, repetition_bytes = 0;
  bool compressed = true;
};

// CPU owns this cursor. A pending read lends its writable range exclusively to
// the I/O task; CompleteRead is called on CPU after that task has completed.
class PageInput {
 public:
  PageInput(std::shared_ptr<QueryBudget> budget, int64_t offset, int64_t length);
  bool Prepare(bool header_only = false);
  bool PrepareFragments(uint8_t value_width);
  const Page& header() const { return page_; }
  bool has_header() const { return header_bytes_ != 0; }
  std::span<const std::byte> buffered_payload() {
    // A pending read contains initialized prefix bytes followed by an unfilled range.
    // Fragmented input exposes only its contiguous, initialized first span.
    const std::span<const std::byte> bytes = split_at_ ?
        std::span<const std::byte>{prefix_.data(), prefix_.size()} : pending() ?
        std::span<const std::byte>{pending_.data(), prefix_bytes_} :
        std::span<const std::byte>{window_.data(), window_.size()};
    if (!header_bytes_ || bytes.size() <= header_bytes_) return {};
    return bytes.subspan(header_bytes_, std::min(bytes.size() - header_bytes_, payload_size()));
  }
  std::size_t payload_size() const { return page_bytes_ - header_bytes_; }
  bool has_payload() const { return header_bytes_ && split_at_ + window_.size() >= page_bytes_; }
  int64_t range_end() const { return offset_ + remaining_; }
  Page Take();
  void Skip();
  bool pending() const { return pending_.size() != 0; }
  int64_t read_offset() const { return offset_ + split_at_ + prefix_bytes_; }
  std::span<std::byte> read_buffer() {
    return {pending_.data() + prefix_bytes_, read_bytes_ - prefix_bytes_};
  }
  void AdvanceRead(std::size_t bytes);
  void CompleteRead();
 private:
  void Request(std::size_t bytes);
  std::shared_ptr<QueryBudget> budget_;
  int64_t offset_, remaining_;
  Buffer window_, prefix_, spare_;
  MutableBuffer pending_;
  Page page_;
  std::size_t header_bytes_ = 0, page_bytes_ = 0;
  std::size_t prefix_bytes_ = 0, read_bytes_ = 0;
  std::size_t split_at_ = 0;
};
}  // namespace quixote::detail::parquet_scan
