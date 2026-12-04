// SPDX-License-Identifier: MIT
#include "page_header.h"
#include <algorithm>
#include <array>
#include <bit>
#include <limits>
#include "quixote/error.h"

namespace quixote::detail::parquet_scan {
namespace {
// Apache Thrift compact-protocol wire types. Struct booleans live in the tag.
enum CompactType : uint8_t {
  kStop, kTrue, kFalse, kByte, kI16, kI32, kI64, kDouble,
  kBinary, kList, kSet, kMap, kStruct, kUuid
};
[[noreturn]] void Invalid(const char* message) { throw EngineError(ErrorCode::Invalid, message); }

class HeaderReader {
 public:
  explicit HeaderReader(std::span<const std::byte> input)
      : input_(input.first(std::min(input.size(), kMaxPageHeader))) {}

  std::optional<ParsedPageHeader> Read() {
    std::array<int32_t, 3> sizes{};
    std::array<Subheader, 3> data{};
    unsigned present = 0, subheaders = 0;
    int32_t field = 0;
    while (!incomplete_) {
      const auto type = Field(field);
      if (type == kStop) break;
      if (type == kI32 && field >= 1 && field <= 3) {
        sizes[field - 1] = I32(); present |= 1u << (field - 1);
      } else if (type == kStruct && (field == 5 || field == 7 || field == 8)) {
        const unsigned index = field == 5 ? 0 : field == 7 ? 1 : 2;
        data[index] = ReadSubheader(index);
        subheaders |= 1u << index;
      } else {
        Skip(type, 2, true);
      }
    }
    if (incomplete_) return std::nullopt;
    if (present != 7) Invalid("missing required Parquet page field");
    if (sizes[1] < 0 || sizes[2] < 0) Invalid("negative Parquet page size");
    ParsedPageHeader result{.page = {}, .bytes = position_,
                            .compressed_size = static_cast<uint32_t>(sizes[2])};
    auto& page = result.page;
    page.type = sizes[0]; page.uncompressed_size = sizes[1];
    switch (page.type) {
      case 0:  // DATA_PAGE
        if (!(subheaders & 1)) Invalid("missing Parquet data header");
        page.num_values = data[0].values[0]; page.encoding = data[0].values[1];
        page.definition_encoding = data[0].values[2];
        break;
      case 2:  // DICTIONARY_PAGE
        if (!(subheaders & 2)) Invalid("missing Parquet dictionary header");
        page.num_values = data[1].values[0]; page.encoding = data[1].values[1];
        break;
      case 3:  // DATA_PAGE_V2
        if (!(subheaders & 4)) Invalid("missing Parquet V2 data header");
        page.num_values = data[2].values[0]; page.num_nulls = data[2].values[1];
        page.num_rows = data[2].values[2]; page.encoding = data[2].values[3];
        page.definition_bytes = data[2].values[4]; page.repetition_bytes = data[2].values[5];
        page.compressed = data[2].compressed;
        break;
      default: break;  // Index/unknown page bodies are skipped by ColumnReader.
    }
    return result;
  }

 private:
  struct Subheader {
    std::array<int32_t, 6> values{};
    bool compressed = true;
  };

  uint8_t Byte() {
    if (position_ == input_.size()) { incomplete_ = true; return 0; }
    return std::to_integer<uint8_t>(input_[position_++]);
  }

  template <unsigned bits> uint64_t Varint() {
    uint64_t value = 0;
    for (unsigned shift = 0; shift < 64; shift += 7) {
      const auto byte = Byte();
      if (incomplete_) return 0;
      if (shift == 63 && byte > 1)
        Invalid("Parquet header varint overflow");
      value |= uint64_t(byte & 127) << shift;
      if constexpr (bits == 32) {
        if (value > std::numeric_limits<uint32_t>::max()) Invalid("Parquet header varint overflow");
      }
      if (!(byte & 128)) return value;
    }
    Invalid("Parquet header varint exceeds size limit");
  }

  int32_t I32() {
    const auto value = static_cast<uint32_t>(Varint<32>());
    return std::bit_cast<int32_t>((value >> 1) ^ (uint32_t{0} - (value & 1)));
  }

  uint8_t Field(int32_t& previous) {
    const auto tag = Byte();
    const auto type = tag & 15;
    if (type == kStop) return kStop;
    if (type > kUuid) Invalid("invalid Parquet compact field type");
    previous = tag >> 4 ? previous + (tag >> 4) : I32();
    if (!incomplete_ && (previous < std::numeric_limits<int16_t>::min() ||
                        previous > std::numeric_limits<int16_t>::max()))
      Invalid("Parquet header field id overflow");
    return type;
  }

  void SkipBytes(uint32_t bytes) {
    if (bytes > input_.size() - position_) { incomplete_ = true; position_ = input_.size(); }
    else position_ += bytes;
  }

  uint32_t ContainerSize(uint32_t size) {
    if (!incomplete_ && size > 1000000) Invalid("Parquet header container exceeds size limit");
    return size;
  }

  void Skip(uint8_t type, unsigned depth, bool field) {
    if (depth > 64) Invalid("Parquet header exceeds nesting limit");
    switch (type) {
      case kTrue: case kFalse:
        if (!field) {
          const auto value = Byte();
          if (!incomplete_ && value != kTrue && value != kFalse)
            Invalid("invalid Parquet compact boolean");
        }
        break;
      case kByte: SkipBytes(1); break;
      case kI16: case kI32: (void)Varint<32>(); break;
      case kI64: (void)Varint<64>(); break;
      case kDouble: SkipBytes(8); break;
      case kUuid: SkipBytes(16); break;
      case kBinary: {
        const auto bytes = Varint<32>();
        if (bytes > kMaxPageHeader) Invalid("Parquet header binary exceeds size limit");
        SkipBytes(bytes);
        break;
      }
      case kStruct: {
        int32_t id = 0;
        while (!incomplete_) {
          const auto member = Field(id);
          if (member == kStop) break;
          Skip(member, depth + 1, true);
        }
        break;
      }
      case kList: case kSet: {
        const auto tag = Byte();
        if (!incomplete_ && (tag & 15) > kUuid) Invalid("invalid Parquet compact element type");
        const auto size = ContainerSize(tag >> 4 == 15 ? Varint<32>() : tag >> 4);
        for (uint32_t i = 0; i < size && !incomplete_; ++i) Skip(tag & 15, depth + 1, false);
        break;
      }
      case kMap: {
        const auto size = ContainerSize(Varint<32>());
        if (!size || incomplete_) break;
        const auto tag = Byte();
        if (!incomplete_ && ((tag >> 4) > kUuid || (tag & 15) > kUuid))
          Invalid("invalid Parquet compact map type");
        for (uint32_t i = 0; i < size && !incomplete_; ++i) {
          Skip(tag >> 4, depth + 1, false);
          if (!incomplete_) Skip(tag & 15, depth + 1, false);
        }
        break;
      }
      default: Invalid("invalid Parquet compact element type");
    }
  }

  Subheader ReadSubheader(unsigned index) {
    Subheader data;
    const unsigned required = index == 0 ? 4 : index == 1 ? 2 : 6;
    unsigned present = 0;
    int32_t field = 0;
    while (!incomplete_) {
      const auto type = Field(field);
      if (type == kStop) break;
      if (type == kI32 && field >= 1 && static_cast<unsigned>(field) <= required) {
        data.values[field - 1] = I32(); present |= 1u << (field - 1);
      } else if (index == 2 && field == 7 && (type == kTrue || type == kFalse)) {
        data.compressed = type == kTrue;
      } else {
        Skip(type, 3, true);
      }
    }
    if (!incomplete_ && present != (1u << required) - 1)
      Invalid("missing required Parquet page subheader field");
    return data;
  }

  std::span<const std::byte> input_;
  std::size_t position_ = 0;
  bool incomplete_ = false;
};
}  // namespace

std::optional<ParsedPageHeader> ParsePageHeader(std::span<const std::byte> input) {
  return HeaderReader(input).Read();
}
}  // namespace quixote::detail::parquet_scan
