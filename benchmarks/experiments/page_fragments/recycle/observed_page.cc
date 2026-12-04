// SPDX-License-Identifier: MIT
#include "page.h"
#include "allocation_observer.h"
#include <algorithm>
#include <cstring>
#include "vendor/thrift/protocol/TCompactProtocol.h"
#include "vendor/thrift/transport/TBufferTransports.h"
#include "vendor/parquet/parquet_types.h"
#include "quixote/error.h"

namespace quixote::detail::parquet_scan {
namespace {
constexpr std::size_t kLookahead = 16 << 10;
constexpr std::size_t kMaxHeader = 16 << 20;
namespace thrift = quixote_thrift::thrift;
using Transport = thrift::transport::TMemoryBuffer;
using Compact = thrift::protocol::TCompactProtocolT<Transport>;
using TransportError = thrift::transport::TTransportException;
using ProtocolError = thrift::protocol::TProtocolException;
[[noreturn]] void Invalid(const char* message) { throw EngineError(ErrorCode::Invalid, message); }

// Page statistics are not consumed by this reader. Let Thrift decode framing,
// but skip binary fields without allocating strings proportional to their size.
class HeaderProtocol : public Compact {
 public:
  explicit HeaderProtocol(std::shared_ptr<Transport> input)
      : Compact(input, kMaxHeader, 1000000), input_(std::move(input)) {}
  uint32_t readBinary(std::string&) {
    int32_t size;
    const auto prefix = readVarint32(size);
    if (size < 0) throw ProtocolError(ProtocolError::NEGATIVE_SIZE);
    if (size > kMaxHeader) throw ProtocolError(ProtocolError::SIZE_LIMIT);
    if (static_cast<uint32_t>(size) > input_->available_read())
      throw TransportError(TransportError::END_OF_FILE);
    input_->consume(size);
    return prefix + size;
  }
  uint32_t readString(std::string& value) { return readBinary(value); }
  uint32_t skip(thrift::protocol::TType type) { return thrift::protocol::skip(*this, type); }
 private:
  std::shared_ptr<Transport> input_;
};
}

PageInput::PageInput(std::shared_ptr<QueryBudget> budget, int64_t offset, int64_t length)
    : budget_(std::move(budget)), offset_(offset), remaining_(length) {}

void PageInput::Request(std::size_t bytes) {
  bytes = std::min<uint64_t>(remaining_, bytes);
  if (bytes <= window_.size()) Invalid("truncated Parquet page");
  prefix_bytes_ = window_.size();
  read_bytes_ = bytes;
  const auto* prefix = window_.data();
  pending_ = MutableBuffer::TryReuse(budget_, window_, bytes);
  if (!pending_.size()) pending_ = MutableBuffer::TryReuse(budget_, spare_, bytes);
  if (!pending_.size()) {
    spare_ = {};
    pending_ = MutableBuffer::Allocate(budget_, bytes, 64, PageMemoryResource());
  }
  if (prefix_bytes_) std::memmove(pending_.data(), prefix, prefix_bytes_);
  window_ = {};
}

void PageInput::CompleteRead() {
  if (pending()) window_ = std::move(pending_).Freeze().Slice(0, read_bytes_);
}

void PageInput::AdvanceRead(std::size_t bytes) {
  if (!pending() || bytes > read_bytes_ - prefix_bytes_)
    throw EngineError(ErrorCode::Internal, "invalid page read completion");
  prefix_bytes_ += bytes;
  if (prefix_bytes_ == read_bytes_) CompleteRead();
}

bool PageInput::Prepare(bool header_only) {
  if (pending()) throw EngineError(ErrorCode::Internal, "page input resumed before read completion");
  if (!header_bytes_) {
    if (!window_.size()) { Request(kLookahead); return false; }
    const auto bytes = std::min(window_.size(), kMaxHeader);
    auto input = std::make_shared<Transport>(
        reinterpret_cast<uint8_t*>(const_cast<std::byte*>(window_.data())), bytes, Transport::OBSERVE);
    HeaderProtocol protocol(input);
    parquet_format::PageHeader header;
    try {
      header.read(&protocol);
    } catch (const TransportError& error) {
      // The only recoverable parser failure is an incomplete input window.
      if (error.getType() != TransportError::END_OF_FILE) Invalid(error.what());
      if (bytes == kMaxHeader) Invalid("Parquet page header exceeds size limit");
      Request(std::max(kLookahead, bytes * 2));
      return false;
    } catch (const thrift::TException& error) {
      Invalid(error.what());
    }
    header_bytes_ = bytes - input->available_read();
    if (header.compressed_page_size < 0 || header.uncompressed_page_size < 0)
      Invalid("negative Parquet page size");
    page_bytes_ = header_bytes_ + static_cast<std::size_t>(header.compressed_page_size);
    if (page_bytes_ > static_cast<uint64_t>(remaining_)) Invalid("Parquet page exceeds column range");
    page_ = {};
    page_.type = header.type;
    page_.uncompressed_size = header.uncompressed_page_size;
    switch (header.type) {
      case parquet_format::PageType::DICTIONARY_PAGE:
        if (!header.__isset.dictionary_page_header) Invalid("missing Parquet dictionary header");
        page_.num_values = header.dictionary_page_header.num_values;
        page_.encoding = header.dictionary_page_header.encoding;
        break;
      case parquet_format::PageType::DATA_PAGE:
        if (!header.__isset.data_page_header) Invalid("missing Parquet data header");
        page_.num_values = header.data_page_header.num_values;
        page_.encoding = header.data_page_header.encoding;
        page_.definition_encoding = header.data_page_header.definition_level_encoding;
        break;
      case parquet_format::PageType::DATA_PAGE_V2: {
        if (!header.__isset.data_page_header_v2) Invalid("missing Parquet V2 data header");
        const auto& v2 = header.data_page_header_v2;
        page_.num_values = v2.num_values;
        page_.encoding = v2.encoding;
        page_.num_rows = v2.num_rows;
        page_.num_nulls = v2.num_nulls;
        page_.definition_bytes = v2.definition_levels_byte_length;
        page_.repetition_bytes = v2.repetition_levels_byte_length;
        page_.compressed = v2.is_compressed;
        break;
      }
      default: break;  // Unknown/index page bodies are skipped by the column cursor.
    }
  }
  if (!header_only && !has_payload()) { Request(page_bytes_ + kLookahead); return false; }
  return true;
}

bool PageInput::PrepareFragments(uint8_t value_width) {
  if (value_width != 4 && value_width != 8 && value_width != 16)
    Invalid("invalid Parquet fragment word width");
  if (!Prepare(true)) return false;
  if (has_payload()) return true;
  const auto complete_values = (window_.size() - header_bytes_) / value_width;
  if (!complete_values) return Prepare();
  const auto split = header_bytes_ + complete_values * value_width;
  const auto requested = std::min<uint64_t>(remaining_, page_bytes_ + kLookahead) - split;
  auto suffix = MutableBuffer::TryReuse(budget_, spare_, requested);
  if (!suffix.size()) {
    spare_ = {};
    suffix = MutableBuffer::Allocate(budget_, requested, 64, PageMemoryResource());
  }
  prefix_ = window_.Slice(0, split);
  pending_ = std::move(suffix);
  split_at_ = split;
  prefix_bytes_ = 0;
  read_bytes_ = requested;
  window_ = {};
  return false;
}

Page PageInput::Take() {
  if (split_at_) {
    page_.data = prefix_.Slice(header_bytes_, split_at_ - header_bytes_);
    page_.continuation = window_.Slice(0, page_bytes_ - split_at_);
  } else page_.data = window_.Slice(header_bytes_, page_bytes_ - header_bytes_);
  auto result = std::move(page_);
  Skip();
  return result;
}

void PageInput::Skip() {
  if (!header_bytes_ || pending())
    throw EngineError(ErrorCode::Internal, "Parquet page skipped before header completion");
  const auto consumed = page_bytes_ - split_at_;
  window_ = window_.size() > consumed ?
      window_.Slice(consumed, window_.size() - consumed) : Buffer{};
  offset_ += page_bytes_;
  remaining_ -= page_bytes_;
  header_bytes_ = page_bytes_ = 0;
  split_at_ = 0;
  spare_ = remaining_ ? std::move(prefix_) : Buffer{};
  prefix_ = {};
  page_ = {};
}
}  // namespace quixote::detail::parquet_scan
