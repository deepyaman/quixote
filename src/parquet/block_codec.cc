// SPDX-License-Identifier: Apache-2.0
#include "block_codec.h"
#include "quixote/error.h"
#include <algorithm>
#include <bit>
#include <cstring>

namespace quixote::detail::parquet_block {
namespace {
using Bytes = std::pmr::vector<std::byte>;
[[noreturn]] void Invalid(const char* message) { throw EngineError(ErrorCode::Invalid, message); }

void SnappyLiteral(Bytes& out, std::span<const std::byte> literal) {
  if (literal.empty()) return;
  uint32_t n = literal.size() - 1;
  if (n < 60) {
    out.push_back(std::byte(n << 2));
  } else {
    const unsigned width = (std::bit_width(n) + 7) / 8;
    out.push_back(std::byte((59 + width) << 2));
    for (unsigned i = 0; i < width; ++i) out.push_back(std::byte(n >> (8 * i)));
  }
  out.insert(out.end(), literal.begin(), literal.end());
}

void Lz4Length(Bytes& out, size_t length) {
  if (length < 15) return;
  length -= 15;
  while (length >= 255) {
    out.push_back(std::byte{255});
    length -= 255;
  }
  out.push_back(std::byte(length));
}

void Lz4Literal(Bytes& out, std::span<const std::byte> literal, size_t match_code) {
  const size_t literals = std::min<size_t>(literal.size(), 15);
  out.push_back(std::byte((literals << 4) | std::min<size_t>(match_code, 15)));
  Lz4Length(out, literal.size());
  out.insert(out.end(), literal.begin(), literal.end());
}
}  // namespace

uint32_t Decoder::ReadLittle(unsigned bytes) {
  if (bytes > input_.size()) Invalid("truncated Parquet compression block");
  uint32_t value = 0;
  for (unsigned i = 0; i < bytes; ++i) value |= uint32_t(input_[i]) << (8 * i);
  input_ = input_.subspan(bytes);
  return value;
}

void Decoder::Begin(ParquetCompression codec, std::span<const std::byte> input,
                    std::span<std::byte> output) {
  input_ = input;
  output_ = output;
  codec_ = codec;
  remaining_ = produced_ = 0;
  match_nibble_ = -1;
  if (codec == ParquetCompression::Snappy) {
    uint32_t length = 0;
    for (unsigned shift = 0;; shift += 7) {
      const auto byte = ReadLittle(1);
      if (shift == 28 && byte > 15) Invalid("invalid Snappy length");
      length |= (byte & 127) << shift;
      if (byte < 128) break;
    }
    if (length != output.size()) Invalid("Snappy length disagrees with Parquet page");
  } else if (input.empty()) Invalid("missing LZ4_RAW token");
}

void Decoder::StartLiteral(size_t length) {
  if (length > output_.size() - produced_ || length > input_.size())
    Invalid("invalid Parquet compression literal length");
  distance_ = 0;
  remaining_ = length;
}

void Decoder::StartCopy(size_t length, size_t distance) {
  if (!distance || distance > produced_ || length > output_.size() - produced_)
    Invalid("invalid Parquet compression match");
  distance_ = distance;
  remaining_ = length;
}

void Decoder::SnappyTag() {
  const auto tag = ReadLittle(1);
  const unsigned kind = tag & 3;
  if (!kind) {
    uint32_t length = tag >> 2;
    if (length >= 60) length = ReadLittle(length - 59);
    if (length >= output_.size() - produced_) Invalid("invalid Snappy literal length");
    StartLiteral(size_t(length) + 1);
  } else if (kind == 1) {
    StartCopy(4 + ((tag >> 2) & 7), ((tag & 224) << 3) | ReadLittle(1));
  } else {
    StartCopy(1 + (tag >> 2), ReadLittle(kind == 2 ? 2 : 4));
  }
}

size_t Decoder::Lz4Length(size_t nibble) {
  if (nibble < 15) return nibble;
  size_t length = 15;
  uint32_t next;
  do {
    next = ReadLittle(1);
    if (length > output_.size() || next > output_.size() - length)
      Invalid("invalid LZ4_RAW length");
    length += next;
  } while (next == 255);
  return length;
}

void Decoder::Lz4Sequence() {
  if (match_nibble_ >= 0) {
    // The final match must start at least 12 bytes before the block ends.
    if (output_.size() - produced_ < 12) Invalid("invalid LZ4_RAW match position");
    const auto distance = ReadLittle(2);
    const size_t code = Lz4Length(match_nibble_);
    // Match length is code + 4, and at least five literals must follow.
    if (code > output_.size() - produced_ - 4 - 5) Invalid("missing LZ4_RAW final literals");
    StartCopy(code + 4, distance);
    match_nibble_ = -1;
  } else {
    const auto token = ReadLittle(1);
    const auto length = Lz4Length(token >> 4);
    StartLiteral(length);
    match_nibble_ = token & 15;
    if (length == input_.size() && produced_ && length < 5)
      Invalid("short LZ4_RAW final literal run");
  }
}

bool Decoder::Advance(size_t& quantum) {
  for (;;) {
    if (!remaining_) {
      if (input_.empty()) {
        if (produced_ != output_.size() ||
            (codec_ == ParquetCompression::Lz4Raw && match_nibble_ < 0))
          Invalid("incomplete Parquet compression block");
        return true;
      }
      if (!quantum) return false;
      if (codec_ == ParquetCompression::Snappy) SnappyTag();
      else Lz4Sequence();
      if (!remaining_) continue;
    }
    if (!quantum) return false;
    const size_t count = std::min(remaining_, quantum);
    auto* dest = output_.data() + produced_;
    if (distance_) {
      // Repeat the previous pattern, doubling the initialized range each copy.
      size_t copied = std::min(count, distance_);
      std::memcpy(dest, dest - distance_, copied);
      while (copied < count) {
        const size_t step = std::min(copied, count - copied);
        std::memcpy(dest + copied, dest, step);
        copied += step;
      }
    } else {
      std::memcpy(dest, input_.data(), count);
      input_ = input_.subspan(count);
    }
    quantum -= count;
    produced_ += count;
    remaining_ -= count;
  }
}

void Encode(ParquetCompression codec, std::span<const std::byte> input,
            std::pmr::vector<uint32_t>& table, Bytes& output) {
  if (input.size() > INT32_MAX)
    throw EngineError(ErrorCode::ResourceLimit, "Parquet block exceeds page size limit");
  const bool snappy = codec == ParquetCompression::Snappy;
  output.clear();
  if (snappy) {
    uint32_t length = input.size();
    while (length >= 128) {
      output.push_back(std::byte((length & 127) | 128));
      length >>= 7;
    }
    output.push_back(std::byte(length));
  }

  // Both formats can use four-byte matches and a two-byte offset. Retain only
  // the most recent position per hash; size the budgeted table for this page.
  const unsigned bits = std::min<unsigned>(12, std::bit_width(input.size()));
  if (input.size() >= 12) table.assign(size_t{1} << bits, UINT32_MAX);
  size_t literal = 0, pos = 0;
  while (input.size() - pos >= 12) {
    uint32_t word;
    std::memcpy(&word, input.data() + pos, 4);
    auto& slot = table[(word * 2654435761U) >> (32 - bits)];
    const size_t prev = slot;
    slot = pos;
    if (prev >= pos || pos - prev > UINT16_MAX || std::memcmp(input.data() + prev, input.data() + pos, 4)) {
      ++pos;
      continue;
    }
    const size_t distance = pos - prev;
    size_t match = 4;
    // Leave the five final literals required by LZ4 block readers.
    const size_t limit = input.size() - pos - (snappy ? 0 : 5);
    while (match < limit && input[prev + match] == input[pos + match]) ++match;
    const auto literals = input.subspan(literal, pos - literal);
    if (snappy) {
      SnappyLiteral(output, literals);
      for (size_t left = match; left;) {
        const auto count = std::min<size_t>(left, 64);
        output.push_back(std::byte(((count - 1) << 2) | 2));
        output.push_back(std::byte(distance));
        output.push_back(std::byte(distance >> 8));
        left -= count;
      }
    } else {
      Lz4Literal(output, literals, match - 4);
      output.push_back(std::byte(distance));
      output.push_back(std::byte(distance >> 8));
      Lz4Length(output, match - 4);
    }
    pos += match;
    literal = pos;
  }
  if (snappy) SnappyLiteral(output, input.subspan(literal));
  else Lz4Literal(output, input.subspan(literal), 0);
}
}  // namespace quixote::detail::parquet_block
