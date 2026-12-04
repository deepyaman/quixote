// SPDX-License-Identifier: MIT
#include <array>
#include <cstring>
#include <iostream>
#include <limits>
#include <vector>
#include "check.h"
#include "parquet/page_header.h"
#include "quixote/error.h"
#include "vendor/parquet/parquet_types.h"
#include "vendor/thrift/protocol/TCompactProtocol.h"
#include "vendor/thrift/transport/TBufferTransports.h"

using namespace quixote;
using namespace quixote::detail::parquet_scan;
namespace thrift = quixote_thrift::thrift;
namespace format = quixote::detail::parquet_format;
using Transport = thrift::transport::TMemoryBuffer;
using Compact = thrift::protocol::TCompactProtocolT<Transport>;

void Literals() {
  const std::array<uint8_t, 17> wire{
      0x15, 0, 0x15, 32, 0x15, 32, 0x2c, 0x15, 4, 0x15, 0, 0x15, 6, 0x15, 6, 0, 0};
  for (std::size_t offset = 0; offset != 16; ++offset) {
    std::vector<std::byte> storage(offset + wire.size() + 8, std::byte{0xa7});
    std::memcpy(storage.data() + offset, wire.data(), wire.size());
    const auto input = std::span<const std::byte>(storage).subspan(offset);
    for (std::size_t prefix = 0; prefix < wire.size(); ++prefix)
      CHECK(!ParsePageHeader(input.first(prefix)));
    const auto result = ParsePageHeader(input);
    CHECK(result && result->bytes == 17 && result->compressed_size == 16);
    CHECK(result->page.type == 0 && result->page.num_values == 2 &&
          result->page.encoding == 0 && result->page.definition_encoding == 3 &&
          result->page.uncompressed_size == 16 && !result->page.data.size());
  }
}

void ThriftHeaders() {
  for (auto type : {format::PageType::DATA_PAGE, format::PageType::DATA_PAGE_V2,
                    format::PageType::DICTIONARY_PAGE, format::PageType::INDEX_PAGE}) {
    for (bool compressed : {false, true}) {
      format::PageHeader header;
      header.__set_type(type);
      header.__set_uncompressed_page_size(30000);
      header.__set_compressed_page_size(23);
      if (type == format::PageType::DATA_PAGE) {
        format::DataPageHeader data;
        data.__set_num_values(12345); data.__set_encoding(format::Encoding::RLE_DICTIONARY);
        data.__set_definition_level_encoding(format::Encoding::RLE);
        data.__set_repetition_level_encoding(format::Encoding::RLE);
        format::Statistics stats;
        stats.__set_min(std::string(20000, 'a'));
        stats.__set_null_count(7); data.__set_statistics(stats);
        header.__set_data_page_header(data);
      } else if (type == format::PageType::DATA_PAGE_V2) {
        format::DataPageHeaderV2 data;
        data.__set_num_values(12345); data.__set_num_nulls(7); data.__set_num_rows(12345);
        data.__set_encoding(format::Encoding::DELTA_BINARY_PACKED);
        data.__set_definition_levels_byte_length(27); data.__set_repetition_levels_byte_length(0);
        if (!compressed) data.__set_is_compressed(false);  // Also test absent/default true.
        header.__set_data_page_header_v2(data);
      } else if (type == format::PageType::DICTIONARY_PAGE) {
        format::DictionaryPageHeader data;
        data.__set_num_values(321); data.__set_encoding(format::Encoding::PLAIN);
        data.__set_is_sorted(true); header.__set_dictionary_page_header(data);
      }
      auto transport = std::make_shared<Transport>(); Compact protocol(transport);
      header.write(&protocol);
      uint8_t* bytes; uint32_t size; transport->getBuffer(&bytes, &size);
      const std::span input(reinterpret_cast<const std::byte*>(bytes), size);
      const auto result = ParsePageHeader(input);
      CHECK(result && result->bytes == size && result->compressed_size == 23 &&
            result->page.uncompressed_size == 30000 && result->page.type == type);
      for (auto cut : {std::size_t{0}, std::size_t{1}, input.size() / 2, input.size() - 1})
        CHECK(!ParsePageHeader(input.first(cut)));
      if (type == format::PageType::DATA_PAGE)
        CHECK(result->page.num_values == 12345 && result->page.encoding == 8 && result->page.definition_encoding == 3);
      if (type == format::PageType::DATA_PAGE_V2)
        CHECK(result->page.num_values == 12345 && result->page.num_rows == 12345 &&
              result->page.num_nulls == 7 && result->page.encoding == 5 &&
              result->page.definition_bytes == 27 && result->page.repetition_bytes == 0 &&
              result->page.compressed == compressed);
      if (type == format::PageType::DICTIONARY_PAGE)
        CHECK(result->page.num_values == 321 && result->page.encoding == 0);
    }
  }
}

void NonminimalVarints() {
  // Type INDEX_PAGE encoded as a non-minimal ten-byte unsigned varint2.
  std::array<uint8_t, 16> wire{0x15, 0x82, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80,
                               0x80, 0x80, 0, 0x15, 32, 0x15, 32, 0};
  auto transport = std::make_shared<Transport>(wire.data(), wire.size(), Transport::OBSERVE);
  Compact protocol(transport);
  format::PageHeader reference; reference.read(&protocol);
  CHECK(reference.type == format::PageType::INDEX_PAGE &&
        reference.uncompressed_page_size == 16 && reference.compressed_page_size == 16);
  const std::span input(reinterpret_cast<const std::byte*>(wire.data()), wire.size());
  const auto parsed = ParsePageHeader(input);
  CHECK(parsed && parsed->bytes == wire.size() && parsed->page.type == 1 &&
        parsed->page.uncompressed_size == 16 && parsed->compressed_size == 16);
  for (std::size_t cut = 0; cut < input.size(); ++cut) CHECK(!ParsePageHeader(input.first(cut)));
}

void UnknownFields() {
  using namespace thrift::protocol;
  auto transport = std::make_shared<Transport>(); Compact p(transport);
  p.writeStructBegin("");
  p.writeFieldBegin("", T_BOOL, 20); p.writeBool(true);
  p.writeFieldBegin("", T_BOOL, 21); p.writeBool(false);
  p.writeFieldBegin("", T_BYTE, 22); p.writeByte(-5);
  p.writeFieldBegin("", T_I16, 23); p.writeI16(-1025);
  p.writeFieldBegin("", T_I64, 24); p.writeI64(std::numeric_limits<int64_t>::min());
  p.writeFieldBegin("", T_DOUBLE, 25); p.writeDouble(1.5);
  p.writeFieldBegin("", T_STRING, 26); p.writeBinary("ignored");
  p.writeFieldBegin("", T_LIST, 27); p.writeListBegin(T_I32, 15);
  for (int i = 0; i < 15; ++i) p.writeI32(i - 7);
  p.writeListEnd();
  p.writeFieldBegin("", T_LIST, 28); p.writeListBegin(T_BOOL, 3);
  p.writeBool(true); p.writeBool(false); p.writeBool(true); p.writeListEnd();
  p.writeFieldBegin("", T_SET, 29); p.writeSetBegin(T_DOUBLE, 2);
  p.writeDouble(1.0); p.writeDouble(-2.0); p.writeSetEnd();
  p.writeFieldBegin("", T_MAP, 30); p.writeMapBegin(T_STRING, T_LIST, 1);
  p.writeString("key"); p.writeListBegin(T_I32, 2); p.writeI32(-1); p.writeI32(32);
  p.writeListEnd(); p.writeMapEnd();
  p.writeFieldBegin("", T_STRUCT, 31); p.writeStructBegin("");
  p.writeFieldBegin("", T_MAP, 1); p.writeMapBegin(T_I32, T_BOOL, 0); p.writeMapEnd();
  p.writeFieldStop(); p.writeStructEnd();
  const uint8_t uuid[16]{};
  p.writeFieldBegin("", T_UUID, 32); p.writeUUID(thrift::TUuid(uuid));
  auto i32 = [&](int16_t id, int32_t value) { p.writeFieldBegin("", T_I32, id); p.writeI32(value); };
  i32(3, 16); i32(1, 1); i32(2, 7); i32(2, 80);
  p.writeFieldBegin("", T_I64, 1); p.writeI64(3);  // Wrong-type duplicate is ignored.
  p.writeFieldStop(); p.writeStructEnd();
  uint8_t* bytes; uint32_t size; transport->getBuffer(&bytes, &size);
  const auto result = ParsePageHeader({reinterpret_cast<const std::byte*>(bytes), size});
  CHECK(result && result->bytes == size && result->page.type == 1 &&
        result->page.uncompressed_size == 80 && result->compressed_size == 16);
  for (uint32_t cut = 0; cut < size; ++cut)
    CHECK(!ParsePageHeader({reinterpret_cast<const std::byte*>(bytes), cut}));
}

void Malformed() {
  std::vector<std::vector<uint8_t>> invalid{
      {0x25, 32, 0x15, 32, 0},  // Missing required type.
      {0x15, 2, 0x25, 32, 0},  // Index page with missing uncompressed size.
      {0x15, 2, 0x15, 32, 0},  // Index page with missing compressed size.
      {0x15, 0, 0x15, 32, 0x15, 32, 0},  // Missing V1 subheader.
      {0x16, 0, 0x15, 32, 0x15, 32, 0},  // Wrong-type required type.
      {0x15, 0, 0x15, 1, 0x15, 2, 0},  // Negative uncompressed size.
      {0x15, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80},
      {0x15, 0xff, 0xff, 0xff, 0xff, 0x10},  // I32 overflow.
      {0x1e},  // Invalid compact field type.
      {0x18, 0x81, 0x80, 0x80, 0x08},  // Binary exceeds header limit.
      {0x19, 0xf5, 0xc1, 0x84, 0x3d},  // Container exceeds one million entries.
      {0x19, 0x0f, 0x05, 2, 2, 0x15, 32, 0x15, 32, 0},  // Invalid type in an empty list.
      {0x15, 0, 0x15, 32, 0x15, 32, 0x2c, 0x15, 4, 0x25, 6, 0x15, 6, 0, 0}};
  invalid.emplace_back(66, 0x1c);  // Nested unknown structs exceed recursion limit.
  invalid.back().insert(invalid.back().end(), 67, 0);
  for (const auto& wire : invalid) {
    bool failed = false;
    try { (void)ParsePageHeader({reinterpret_cast<const std::byte*>(wire.data()), wire.size()}); }
    catch (const EngineError& error) { failed = error.code() == ErrorCode::Invalid; }
    CHECK(failed);
  }
}

int main() {
  try { Literals(); NonminimalVarints(); ThriftHeaders(); UnknownFields(); Malformed(); }
  catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
