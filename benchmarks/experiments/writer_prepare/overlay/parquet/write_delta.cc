// SPDX-License-Identifier: MIT
// Independent implementation of parquet-format's DELTA_BINARY_PACKED encoding.
#include "write_delta.h"
#include "quixote/error.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <limits>
#include <type_traits>
#include <utility>

namespace quixote::detail::parquet_write {
namespace {
void Varint(Bytes& out, uint64_t value) {
  while (value >= 128) { out.push_back(std::byte((value & 127) | 128)); value >>= 7; }
  out.push_back(std::byte(value));
}
template<class Word> uint64_t Zigzag(Word value) {
  return Word((value << 1) ^ (Word{0} - (value >> (sizeof(Word) * 8 - 1))));
}
template<class Word> Word Load(const std::byte* bytes) {
  Word value; std::memcpy(&value, bytes, sizeof(value)); return value;
}
template<unsigned Width, std::size_t I, class Word>
void PackOne(std::array<uint64_t, (Width + 7) / 8>& packed, const Word* data) {
  constexpr unsigned bit = I * Width, shift = bit % 64;
  packed[bit / 64] |= uint64_t(data[I]) << shift;
  if constexpr (shift + Width > 64)
    packed[bit / 64 + 1] |= uint64_t(data[I]) >> (64 - shift);
}
template<unsigned Width, class Word, std::size_t... I>
void PackEight(const Word* data, std::byte* out, std::index_sequence<I...>) {
  std::array<uint64_t, (Width + 7) / 8> packed{};
  (PackOne<Width, I>(packed, data), ...);
  if constexpr (std::endian::native == std::endian::big)
    for (auto& word : packed) word = __builtin_bswap64(word);
  std::memcpy(out, packed.data(), Width);
}
template<unsigned Width, class Word>
void Pack(const Word* data, std::byte* out, std::size_t count) {
  while (count >= 8) {
    PackEight<Width>(data, out, std::make_index_sequence<8>{});
    data += 8; out += Width; count -= 8;
  }
  if (count) {
    std::array<Word, 8> tail{};
    std::copy_n(data, count, tail.data());
    PackEight<Width>(tail.data(), out, std::make_index_sequence<8>{});
  }
}
template<class Word, std::size_t... I>
constexpr auto Packers(std::index_sequence<I...>) {
  using Function = void (*)(const Word*, std::byte*, std::size_t);
  return std::array<Function, sizeof...(I)>{&Pack<I + 1, Word>...};
}
template<bool Select, class Word> bool Encode(std::span<const std::byte> values, Bytes& out) {
  using Signed = std::make_signed_t<Word>;
  // Match Arrow's block geometry, while keeping scratch fixed and context-local.
  constexpr unsigned block = sizeof(Word) == 4 ? 128 : 256, mini = block / 4;
  const auto count = values.size() / sizeof(Word);
  out.clear();
  Word last = count ? Load<Word>(values.data()) : 0;
  Varint(out, block); Varint(out, 4); Varint(out, count); Varint(out, Zigzag(last));
  std::array<Word, block> deltas;
  for (std::size_t start = 1; start < count; start += block) {
    const auto n = std::min<std::size_t>(block, count - start);
    Signed minimum = std::numeric_limits<Signed>::max();
    for (std::size_t i = 0; i < n; ++i) {
      const auto value = Load<Word>(values.data() + (start + i) * sizeof(Word));
      deltas[i] = value - last; last = value;
      minimum = std::min(minimum, std::bit_cast<Signed>(deltas[i]));
    }
    Varint(out, Zigzag(static_cast<Word>(minimum)));
    std::array<uint8_t, 4> widths{};
    std::size_t packed_bytes = 0;
    for (std::size_t m = 0; m * mini < n; ++m) {
      const auto length = std::min<std::size_t>(mini, n - m * mini);
      auto* data = deltas.data() + m * mini;
      Word maximum = 0;
      for (std::size_t i = 0; i < length; ++i) {
        data[i] -= static_cast<Word>(minimum); maximum |= data[i];
      }
      widths[m] = std::bit_width(maximum);
      packed_bytes += mini * widths[m] / 8;
    }
    if constexpr (Select) {
      // Full packing of random pages costs CPU even when PLAIN wins. A format
      // block is enough to reject that common case without a whole-page trial.
      if (start == 1 && out.size() + 4 + packed_bytes >= (n + 1) * sizeof(Word)) return false;
    }
    Append(out, std::as_bytes(std::span(widths)));
    for (std::size_t m = 0; m * mini < n; ++m) {
      const auto length = std::min<std::size_t>(mini, n - m * mini);
      const auto* data = deltas.data() + m * mini;
      const unsigned width = widths[m];
      if (!width) continue;
      const auto begin = out.size(); out.resize(begin + mini * width / 8, std::byte{0});
      // One dispatch per miniblock gives every eight-value group constant
      // shifts and store sizes, including a zero-padded final group.
      static constexpr auto packers = Packers<Word>(std::make_index_sequence<sizeof(Word) * 8>{});
      packers[width - 1](data, out.data() + begin, length);
    }
  }
  return out.size() < values.size();
}
}
void EncodeDelta(std::span<const std::byte> values, unsigned width, Bytes& output) {
  if ((width != 32 && width != 64) || values.size() % (width / 8))
    throw EngineError(ErrorCode::Internal, "invalid Parquet delta integer input");
  if (width == 32) Encode<false, uint32_t>(values, output);
  else Encode<false, uint64_t>(values, output);
}
bool TryEncodeDelta(std::span<const std::byte> values, unsigned width, Bytes& output) {
  if ((width != 32 && width != 64) || values.size() % (width / 8))
    throw EngineError(ErrorCode::Internal, "invalid Parquet delta integer input");
  return width == 32 ? Encode<true, uint32_t>(values, output) : Encode<true, uint64_t>(values, output);
}
}  // namespace quixote::detail::parquet_write
