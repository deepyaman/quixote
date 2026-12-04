// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <cstdint>
#include <cstring>
#include <string_view>
#include "quixote/error.h"

namespace quixote::detail::parquet_scan {
// Reads Thrift compact-protocol bytes in place, without building objects.
// It applies the decoding rules of the vendored TCompactProtocol, so both
// readers accept the same bytes. Every read is checked against the end of
// the buffer.
class CompactReader {
 public:
  enum Type : uint8_t {
    Stop = 0, True = 1, False = 2, Byte = 3, I16 = 4, I32 = 5, I64 = 6, Double = 7,
    Binary = 8, List = 9, Set = 10, Map = 11, Struct = 12, Uuid = 13,
  };
  struct Elements { uint8_t type; uint32_t count; };

  CompactReader(const uint8_t* begin, const uint8_t* end) : p_(begin), end_(end) {}
  const uint8_t* position() const { return p_; }
  size_t remaining() const { return static_cast<size_t>(end_ - p_); }

  // Reads a field header. `id` holds the preceding field's ID, or zero at
  // the start of a struct. Returns Stop at the end of the struct.
  uint8_t Field(int16_t& id) {
    const auto byte = Octet();
    const uint8_t type = byte & 0x0f;
    if (type == Stop) return Stop;
    const auto delta = byte >> 4;
    id = delta ? static_cast<int16_t>(id + delta) : Int16();
    Check(type);
    return type;
  }
  // A Boolean field stores its value in the header; a list element uses one byte.
  bool ElementBool() { return Octet() == True; }
  int16_t Int16() { return static_cast<int16_t>(Int32()); }
  int32_t Int32() {
    const auto raw = static_cast<uint32_t>(Varint());
    return static_cast<int32_t>((raw >> 1) ^ (0u - (raw & 1)));
  }
  int64_t Int64() {
    const auto raw = Varint();
    return static_cast<int64_t>((raw >> 1) ^ (0ull - (raw & 1)));
  }
  std::string_view Bytes() {
    const auto size = static_cast<int32_t>(Varint());
    if (size < 0) Fail("negative length in Parquet metadata");
    if (static_cast<size_t>(size) > remaining()) Fail("Parquet metadata ends inside a value");
    const std::string_view value(reinterpret_cast<const char*>(p_), static_cast<size_t>(size));
    p_ += size;
    return value;
  }
  Elements Sequence() {
    const auto header = Octet();
    int32_t count = header >> 4;
    if (count == 15) count = static_cast<int32_t>(Varint());
    if (count < 0) Fail("negative length in Parquet metadata");
    const uint8_t type = header & 0x0f;
    Check(type);
    // Every element occupies at least one byte.
    if (static_cast<size_t>(count) > remaining()) Fail("Parquet metadata ends inside a list");
    return {type, static_cast<uint32_t>(count)};
  }

  // Passes over one value. `in_struct` is true for a struct field, whose
  // Boolean value lies in its header.
  void Skip(uint8_t type, bool in_struct, int depth = 0) {
    if (depth > kMaxDepth) Fail("Parquet metadata is nested too deeply");
    switch (type) {
      case True: case False:
        if (!in_struct) Octet();
        return;
      case Byte: Octet(); return;
      case I16: case I32: case I64: Varint(); return;
      case Double: Advance(8); return;
      case Binary: Bytes(); return;
      case Uuid: Advance(16); return;
      case List: case Set: {
        const auto elements = Sequence();
        for (uint32_t i = 0; i < elements.count; ++i) Skip(elements.type, false, depth + 1);
        return;
      }
      case Map: {
        const auto count = static_cast<int32_t>(Varint());
        if (count < 0) Fail("negative length in Parquet metadata");
        if (!count) return;
        const auto types = Octet();
        const uint8_t key = types >> 4, value = types & 0x0f;
        Check(key);
        Check(value);
        if (static_cast<size_t>(count) > remaining()) Fail("Parquet metadata ends inside a map");
        for (int32_t i = 0; i < count; ++i) {
          Skip(key, false, depth + 1);
          Skip(value, false, depth + 1);
        }
        return;
      }
      case Struct: {
        int16_t id = 0;
        for (auto field = Field(id); field != Stop; field = Field(id)) Skip(field, true, depth + 1);
        return;
      }
      default: Fail("invalid type in Parquet metadata");
    }
  }

  // Passes over a list whose elements the schema declares as structs. Like
  // the generated readers, it does not consult the element type on the wire.
  void SkipStructs() {
    const auto elements = Sequence();
    for (uint32_t i = 0; i < elements.count; ++i) Skip(Struct, false);
  }

  static constexpr int kMaxDepth = 64;
  [[noreturn]] static void Fail(const char* message) { throw EngineError(ErrorCode::Invalid, message); }

 private:
  static void Check(uint8_t type) { if (type > Uuid) Fail("invalid type in Parquet metadata"); }
  uint8_t Octet() {
    if (p_ == end_) Fail("Parquet metadata ends inside a value");
    return *p_++;
  }
  void Advance(size_t bytes) {
    if (bytes > remaining()) Fail("Parquet metadata ends inside a value");
    p_ += bytes;
  }
  uint64_t Varint() {
    if (p_ != end_ && !(*p_ & 0x80)) return *p_++;
    uint64_t value = 0;
    for (int shift = 0; shift < 70; shift += 7) {
      const auto byte = Octet();
      value |= static_cast<uint64_t>(byte & 0x7f) << (shift < 64 ? shift : 63);
      if (!(byte & 0x80)) return value;
    }
    Fail("variable-length integer in Parquet metadata is too long");
  }
  const uint8_t* p_;
  const uint8_t* end_;
};
}  // namespace quixote::detail::parquet_scan
