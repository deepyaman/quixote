// SPDX-License-Identifier: Apache-2.0
#include "gzip_codec.h"
#include "quixote/error.h"
#include <algorithm>
#include <bit>
#include <cstring>

namespace quixote::detail::parquet_gzip {
namespace {
[[noreturn]] void Invalid(const char* message) { throw EngineError(ErrorCode::Invalid, message); }

constexpr auto crc_table = [] {
  std::array<uint32_t, 256> table{};
  for (unsigned i = 0; i < table.size(); ++i) {
    uint32_t crc = i;
    for (int bit = 0; bit < 8; ++bit) crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320u : 0);
    table[i] = crc;
  }
  return table;
}();

uint32_t UpdateCrc(uint32_t crc, std::span<const std::byte> bytes) {
  for (auto byte : bytes) crc = crc_table[(crc ^ uint8_t(byte)) & 255] ^ (crc >> 8);
  return crc;
}

std::span<const std::byte> Take(std::span<const std::byte>& input, size_t count) {
  if (count > input.size()) Invalid("truncated Gzip page");
  const auto bytes = input.first(count);
  input = input.subspan(count);
  return bytes;
}

uint32_t Little(std::span<const std::byte>& input, unsigned count) {
  const auto bytes = Take(input, count);
  uint32_t value = 0;
  for (unsigned i = 0; i < count; ++i) value |= uint32_t(bytes[i]) << (8 * i);
  return value;
}

// RFC 1951 section 3.2.5. Indices are the symbol minus 257 for lengths,
// or the symbol itself for distances.
constexpr std::array<unsigned, 29> length_base{
    3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258};
constexpr std::array<unsigned, 29> length_bits{
    0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0};
constexpr std::array<unsigned, 30> distance_base{
    1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,
    4097,6145,8193,12289,16385,24577};
constexpr std::array<unsigned, 30> distance_bits{
    0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13};

constexpr auto fixed_lengths = [] {
  std::array<uint8_t, 288> lengths{};
  lengths.fill(8);
  std::fill(lengths.begin() + 144, lengths.begin() + 256, 9);
  std::fill(lengths.begin() + 256, lengths.begin() + 280, 7);
  return lengths;
}();
}  // namespace

void Decoder::Tree::Build(std::span<const uint8_t> lengths, bool code_lengths) {
  counts.fill(0);
  max_bits = 0;
  for (unsigned width : lengths) {
    if (width) ++counts[width];
    max_bits = std::max(max_bits, width);
  }
  // Each unassigned prefix branches in two at the next depth.
  int free = 1;
  std::array<unsigned, 16> offsets{};
  for (unsigned width = 1; width <= max_bits; ++width) {
    free = 2 * free - counts[width];
    if (free < 0) Invalid("oversubscribed DEFLATE Huffman tree");
    offsets[width] = offsets[width - 1] + counts[width - 1];
  }
  // A singleton data tree has a one-bit code. An unused distance tree can
  // be empty. Symbol() rejects a reference to its missing codes.
  if (free && (code_lengths || max_bits > 1)) Invalid("incomplete DEFLATE Huffman tree");
  for (unsigned i = 0; i < lengths.size(); ++i)
    if (auto width = lengths[i]) symbols[offsets[width]++] = i;
}

unsigned Decoder::Bits(unsigned count) {
  while (bit_count_ < count) {
    bits_ |= Little(input_, 1) << bit_count_;
    bit_count_ += 8;
  }
  const unsigned value = bits_ & ((1u << count) - 1);
  bits_ >>= count;
  bit_count_ -= count;
  return value;
}

unsigned Decoder::Symbol(const Tree& tree) {
  // Huffman codes arrive MSB first within the LSB-packed bit stream.
  unsigned code = 0, first = 0, offset = 0;
  for (unsigned width = 1; width <= tree.max_bits; ++width) {
    code = 2 * code + Bits(1);
    unsigned count = tree.counts[width];
    if (code < first + count) return tree.symbols[offset + code - first];
    first = 2 * (first + count);
    offset += count;
  }
  Invalid("invalid DEFLATE Huffman code");
}

void Decoder::DynamicTrees() {
  const unsigned literals = 257 + Bits(5);
  const unsigned distances = 1 + Bits(5);
  const unsigned widths = 4 + Bits(4);
  if (literals > 286) Invalid("invalid DEFLATE literal count");
  constexpr unsigned order[]{16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15};
  std::array<uint8_t, 19> alphabet{};
  for (unsigned i = 0; i < widths; ++i) alphabet[order[i]] = Bits(3);
  literals_.Build(alphabet, true);
  std::array<uint8_t, 286 + 32> lengths;
  for (unsigned i = 0; i < literals + distances;) {
    unsigned value = Symbol(literals_), repeat = 1;
    if (value == 16) {
      if (!i) Invalid("missing previous DEFLATE code length");
      value = lengths[i - 1];
      repeat = 3 + Bits(2);
    } else if (value >= 17) {
      repeat = value == 17 ? 3 + Bits(3) : 11 + Bits(7);
      value = 0;
    }
    if (repeat > literals + distances - i) Invalid("too many DEFLATE code lengths");
    std::fill_n(lengths.begin() + i, repeat, value);
    i += repeat;
  }
  if (!lengths[256]) Invalid("missing DEFLATE end-of-block code");
  literals_.Build(std::span(lengths).first(literals));
  distances_.Build(std::span(lengths).subspan(literals, distances));
}

void Decoder::Begin(std::span<const std::byte> input, std::span<std::byte> output) {
  input_ = input;
  output_ = output;
  produced_ = remaining_ = 0;
  phase_ = Phase::Member;
}

void Decoder::MemberHeader() {
  const auto start = input_;
  const auto header = Take(input_, 10);
  flags_ = uint8_t(header[3]);
  if (header[0] != std::byte{31} || header[1] != std::byte{139} || header[2] != std::byte{8} ||
      (flags_ & 0xe0)) Invalid("invalid Gzip header");
  if (flags_ & 4) {
    const auto length = Little(input_, 2);
    Take(input_, length);
  }
  header_crc_ = ~uint32_t{0};
  if (flags_ & 2) header_crc_ = UpdateCrc(header_crc_, start.first(start.size() - input_.size()));
  crc_ = ~uint32_t{0};
  member_start_ = produced_;
  bit_count_ = bits_ = 0;
  phase_ = Phase::NameComment;
}

void Decoder::BlockHeader() {
  final_ = Bits(1);
  switch (Bits(2)) {
    case 0: {
      bits_ = bit_count_ = 0;
      remaining_ = Little(input_, 2);
      if (Little(input_, 2) != (remaining_ ^ 65535)) Invalid("invalid DEFLATE stored length");
      if (remaining_ > output_.size() - produced_) Invalid("DEFLATE stored block exceeds page");
      distance_ = 0;
      phase_ = Phase::Stored;
      return;
    }
    case 1: {
      literals_.Build(fixed_lengths);
      std::array<uint8_t, 32> distances;
      distances.fill(5);
      distances_.Build(distances);
      break;
    }
    case 2: DynamicTrees(); break;
    default: Invalid("reserved DEFLATE block type");
  }
  phase_ = Phase::Codes;
}

void Decoder::EndBlock() {
  phase_ = final_ ? Phase::Trailer : Phase::Block;
}

void Decoder::Token() {
  const unsigned symbol = Symbol(literals_);
  if (symbol < 256) {
    if (produced_ == output_.size()) Invalid("DEFLATE literal exceeds page");
    output_[produced_++] = std::byte(symbol);
    crc_ = UpdateCrc(crc_, output_.subspan(produced_ - 1, 1));
  } else if (symbol == 256) {
    EndBlock();
  } else {
    if (symbol > 285) Invalid("reserved DEFLATE length code");
    remaining_ = length_base[symbol - 257] + Bits(length_bits[symbol - 257]);
    const auto dist = Symbol(distances_);
    if (dist >= distance_base.size()) Invalid("reserved DEFLATE distance code");
    distance_ = distance_base[dist] + Bits(distance_bits[dist]);
    if (distance_ > produced_ - member_start_ || remaining_ > output_.size() - produced_)
      Invalid("invalid DEFLATE back-reference");
  }
}

void Decoder::Copy(size_t count) {
  auto dest = output_.subspan(produced_, count);
  if (distance_) {
    for (size_t i = 0; i < count; ++i) dest[i] = output_[produced_ - distance_ + i];
  } else {
    const auto bytes = Take(input_, count);
    std::memcpy(dest.data(), bytes.data(), count);
  }
  crc_ = UpdateCrc(crc_, dest);
  produced_ += count;
  remaining_ -= count;
}

bool Decoder::Advance(size_t& quantum) {
  while (quantum && phase_ != Phase::Done) {
    if (remaining_) {
      const auto count = std::min(remaining_, quantum);
      Copy(count);
      quantum -= count;
      continue;
    }
    --quantum;  // Charge empty blocks and members as well as emitted bytes.
    switch (phase_) {
      case Phase::Member: MemberHeader(); break;
      case Phase::NameComment:
        if (flags_ & 24) {
          if (input_.empty()) Invalid("truncated Gzip name or comment");
          const auto part = input_.first(std::min(input_.size(), quantum + 1));
          auto end = std::find(part.begin(), part.end(), std::byte{0});
          size_t size = end - part.begin();
          if (end != part.end()) {
            ++size;
            flags_ &= ~((flags_ & 8) ? 8u : 16u);
          }
          const auto field = Take(input_, size);
          if (flags_ & 2) header_crc_ = UpdateCrc(header_crc_, field);
          quantum -= size - 1;
        } else {
          if ((flags_ & 2) && Little(input_, 2) != (~header_crc_ & 65535))
            Invalid("Gzip header CRC mismatch");
          phase_ = Phase::Block;
        }
        break;
      case Phase::Block: BlockHeader(); break;
      case Phase::Stored: EndBlock(); break;
      case Phase::Codes: Token(); break;
      case Phase::Trailer:
        if (Little(input_, 4) != ~crc_) Invalid("Gzip CRC32 mismatch");
        if (Little(input_, 4) != uint32_t(produced_ - member_start_)) Invalid("Gzip ISIZE mismatch");
        if (input_.empty() && produced_ != output_.size()) Invalid("Gzip size disagrees with Parquet page");
        phase_ = input_.empty() ? Phase::Done : Phase::Member;
        break;
      case Phase::Done: break;
    }
  }
  return phase_ == Phase::Done;
}

namespace {
using Bytes = std::pmr::vector<std::byte>;

void AppendLittle(Bytes& out, uint32_t value, unsigned bytes) {
  for (unsigned i = 0; i < bytes; ++i) out.push_back(std::byte(value >> (8 * i)));
}

constexpr unsigned Reverse(unsigned code, unsigned width) {
  unsigned reversed = 0;
  for (unsigned i = 0; i < width; ++i) {
    reversed = (reversed << 1) | (code & 1);
    code >>= 1;
  }
  return reversed;
}

constexpr auto fixed_codes = [] {
  std::array<unsigned, 288> codes{};
  // First canonical code at each occupied depth (RFC 1951 section 3.2.6).
  std::array<unsigned, 10> next{};
  next[7] = 0;
  next[8] = 48;
  next[9] = 400;
  for (unsigned i = 0; i < codes.size(); ++i) {
    const auto width = fixed_lengths[i];
    codes[i] = Reverse(next[width]++, width);
  }
  return codes;
}();

class BitWriter {
 public:
  explicit BitWriter(Bytes& out) : out_(out) {}
  void Put(unsigned value, unsigned width) {
    bits_ |= value << count_;
    count_ += width;
    while (count_ >= 8) {
      out_.push_back(std::byte(bits_));
      bits_ >>= 8;
      count_ -= 8;
    }
  }
  void Literal(unsigned symbol) { Put(fixed_codes[symbol], fixed_lengths[symbol]); }
  void Match(unsigned length, unsigned distance) {
    const auto l = std::upper_bound(length_base.begin(), length_base.end(), length) - length_base.begin() - 1;
    Literal(257 + l);
    Put(length - length_base[l], length_bits[l]);
    const auto d = std::upper_bound(distance_base.begin(), distance_base.end(), distance) - distance_base.begin() - 1;
    Put(Reverse(d, 5), 5);
    Put(distance - distance_base[d], distance_bits[d]);
  }
  void Finish() {
    Literal(256);
    if (count_) out_.push_back(std::byte(bits_));
  }

 private:
  Bytes& out_;
  unsigned bits_ = 0, count_ = 0;
};

void FixedBlock(std::span<const std::byte> input, std::pmr::vector<uint32_t>& table, Bytes& out) {
  BitWriter bits(out);
  bits.Put(3, 3);  // Final block, fixed Huffman codes.
  const unsigned hash_bits = std::min<unsigned>(15, std::bit_width(input.size()));
  const size_t buckets = size_t{1} << hash_bits;
  constexpr size_t window = 32768;
  if (input.size() >= 3) table.assign(buckets + std::min(window, input.size()), UINT32_MAX);
  auto insert = [&](size_t pos) {
    uint32_t key = uint32_t(input[pos]) | (uint32_t(input[pos + 1]) << 8) | (uint32_t(input[pos + 2]) << 16);
    auto& head = table[(key * 2654435761u) >> (32 - hash_bits)];
    const auto previous = head;
    table[buckets + pos % window] = previous;
    head = static_cast<uint32_t>(pos);
    return previous;
  };
  size_t pos = 0;
  while (input.size() - pos >= 3) {
    const size_t limit = std::min<size_t>(258, input.size() - pos);
    size_t best = 2, distance = 0;
    size_t prev = insert(pos);
    for (unsigned probes = 0; probes < 32 && prev < pos && pos - prev <= window; ++probes) {
      size_t length = 0;
      while (length < limit && input[prev + length] == input[pos + length]) ++length;
      if (length > best) {
        best = length;
        distance = pos - prev;
        if (length == limit) break;
      }
      if (pos - prev == window) break;  // Inserting pos reused this link.
      prev = table[buckets + prev % window];
    }
    if (distance) {
      bits.Match(best, distance);
      const auto end = pos + best;
      for (size_t skipped = pos + 1; skipped < end && input.size() - skipped >= 3; ++skipped)
        insert(skipped);
      pos = end;
    } else {
      bits.Literal(uint8_t(input[pos++]));
    }
  }
  while (pos < input.size()) bits.Literal(uint8_t(input[pos++]));
  bits.Finish();
}

void StoredBlocks(std::span<const std::byte> input, Bytes& out) {
  do {
    const size_t size = std::min<size_t>(input.size(), 65535);
    out.push_back(std::byte(size == input.size()));
    AppendLittle(out, size, 2);
    AppendLittle(out, size ^ 65535u, 2);
    out.insert(out.end(), input.begin(), input.begin() + size);
    input = input.subspan(size);
  } while (!input.empty());
}
}  // namespace

void Encode(std::span<const std::byte> input, std::pmr::vector<uint32_t>& table, Bytes& output) {
  if (input.size() > INT32_MAX)
    throw EngineError(ErrorCode::ResourceLimit, "Gzip input exceeds Parquet page limit");
  constexpr uint8_t header[]{31,139,8,0,0,0,0,0,0,255};
  output.clear();
  for (auto byte : header) output.push_back(std::byte(byte));
  FixedBlock(input, table, output);
  const size_t blocks = std::max<size_t>(1, (input.size() + 65534) / 65535);
  if (output.size() - sizeof(header) > input.size() + 5 * blocks) {
    output.resize(sizeof(header));
    StoredBlocks(input, output);
  }
  AppendLittle(output, ~UpdateCrc(~uint32_t{0}, input), 4);
  AppendLittle(output, input.size(), 4);
}
}  // namespace quixote::detail::parquet_gzip
