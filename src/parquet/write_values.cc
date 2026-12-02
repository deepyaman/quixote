// SPDX-License-Identifier: Apache-2.0
#include "write_values.h"
#include "write_delta.h"
#include <bit>

namespace quixote::detail::parquet_write {
namespace {
template <typename T>
T LoadInteger(std::string_view value) {
  T n;
  std::memcpy(&n, value.data(), sizeof(n));
  return n;
}
}
Int128 IntegerValue(Type type, std::string_view value) {
  switch (type.id()) {
    case TypeId::kDate64: {
      const auto ms = LoadInteger<int64_t>(value);
      if (ms % 86400000) throw EngineError(ErrorCode::Invalid, "Parquet DATE requires midnight Date64 values");
      const auto day = ms / 86400000;
      if (day < INT32_MIN || day > INT32_MAX) throw EngineError(ErrorCode::Invalid, "Parquet DATE overflow");
      return day;
    }
    case TypeId::Int8: return LoadInteger<int8_t>(value);
    case TypeId::UInt8: return LoadInteger<uint8_t>(value);
    case TypeId::Int16: return LoadInteger<int16_t>(value);
    case TypeId::UInt16: return LoadInteger<uint16_t>(value);
    case TypeId::Date32: case TypeId::Int32: return LoadInteger<int32_t>(value);
    case TypeId::UInt32: return LoadInteger<uint32_t>(value);
    case TypeId::UInt64: return LoadInteger<uint64_t>(value);
    default: return LoadInteger<int64_t>(value);
  }
}
namespace {
void AppendValue(Type type, std::string_view value, Bytes& out) {
  if (value.size() + 4 > size_t(INT32_MAX) - out.size())
    throw EngineError(ErrorCode::ResourceLimit, "Parquet page exceeds format limit");
  if (type.has_byte_offsets()) {
    uint32_t size = value.size();
    for (unsigned shift = 0; shift < 32; shift += 8) out.push_back(std::byte(size >> shift));
  }
  int32_t physical;
  if (type == Type::Date64() || (type.integer_bits() && type.integer_bits() < 32)) {
    physical = static_cast<int32_t>(IntegerValue(type, value));
    value = {reinterpret_cast<const char*>(&physical), sizeof(physical)};
  }
  auto bytes = std::as_bytes(std::span(value));
  out.insert(out.end(), bytes.begin(), bytes.end());
  if constexpr (std::endian::native == std::endian::big)
    if (!type.has_byte_offsets()) std::reverse(out.end() - bytes.size(), out.end());
}

// One bit-packed hybrid run, padded to eight ids as required by Parquet.
void EncodeIds(std::span<const std::string_view> values, const WriteDictionary& dict, Bytes& out) {
  const unsigned width = std::bit_width(static_cast<uint32_t>(dict.size() - 1));
  out.clear();
  out.push_back(std::byte(width));
  auto groups = (values.size() + 7) / 8;
  auto header = groups * 2 + 1;
  while (header >= 128) {
    out.push_back(std::byte((header & 127) | 128));
    header >>= 7;
  }
  out.push_back(std::byte(header));
  size_t bit = out.size() * 8;
  out.resize(out.size() + groups * width, std::byte{});
  for (auto value : values) {
    uint64_t word = uint64_t(dict.find(value)->second) << (bit % 8);
    for (unsigned j = 0; j < (bit % 8 + width + 7) / 8; ++j)
      out[bit / 8 + j] |= std::byte(word >> (8 * j));
    bit += width;
  }
}
}  // namespace
ValueEncoding EncodePageValues(Type type, std::span<const std::string_view> values, bool first_page,
                               WriteDictionary& dictionary, Bytes& dictionary_page, Bytes& output,
                               int64_t& byte_array_data_bytes) {
  auto* resource = output.get_allocator().resource();
  ValueEncoding best = Plain;
  output.clear();
  dictionary_page.clear();
  if (values.empty()) return best;
  if (!type.has_byte_offsets())
    for (auto value : values) AppendValue(type, value, output);
  Bytes trial(resource);
  if (type == Type::Int32 || type == Type::Date64()) {
    if constexpr (std::endian::native == std::endian::little) {
      if (TryEncodeDelta(output, 32, trial)) {
        output.swap(trial);
        best = Delta;
      }
    }
  } else if (type.has_byte_offsets()) {
    std::pmr::vector<int32_t> lengths(resource), prefixes(resource);
    std::string_view previous;
    size_t plain_size = 0, prefix_size = 0;
    lengths.reserve(values.size());
    prefixes.reserve(values.size());
    for (auto v : values) {
      if (v.size() + 4 > size_t(INT32_MAX) - plain_size)
        throw EngineError(ErrorCode::ResourceLimit, "Parquet page exceeds format limit");
      plain_size += 4 + v.size();
      lengths.push_back(v.size());
      const auto prefix = std::mismatch(v.begin(), v.end(), previous.begin(), previous.end()).first - v.begin();
      prefixes.push_back(prefix);
      prefix_size += prefix;
      previous = v;
    }
    const auto data_size = plain_size - 4 * values.size();
    byte_array_data_bytes += data_size;
    EncodeDelta(std::as_bytes(std::span(lengths)), 32, output);
    size_t best_size = plain_size;
    if (output.size() + data_size < best_size) {
      best = DeltaLength;
      best_size = output.size() + data_size;
    }
    for (size_t i = 0; i < lengths.size(); ++i) lengths[i] -= prefixes[i];
    EncodeDelta(std::as_bytes(std::span(prefixes)), 32, trial);
    Bytes suffix_lengths(resource);
    EncodeDelta(std::as_bytes(std::span(lengths)), 32, suffix_lengths);
    const auto suffix_size = trial.size() + suffix_lengths.size() + (data_size - prefix_size);
    if (suffix_size < best_size) {
      best = DeltaBytes;
      best_size = suffix_size;
    }
    // The length streams determine the winner before we copy any string data.
    output.reserve(best_size);
    if (best == Plain) {
      output.clear();
      for (auto value : values) AppendValue(type, value, output);
    } else {
      if (best == DeltaBytes) {
        output.assign(trial.begin(), trial.end());
        output.insert(output.end(), suffix_lengths.begin(), suffix_lengths.end());
      }
      const size_t header = output.size();
      output.resize(best_size);
      auto* dst = output.data() + header;
      for (size_t i = 0; i < values.size(); ++i) {
        const auto value = values[i].substr(best == DeltaBytes ? prefixes[i] : 0);
        if (value.empty()) continue;
        std::memcpy(dst, value.data(), value.size());
        dst += value.size();
      }
    }
  }
  size_t dictionary_bytes = 0;
  if (first_page) {
    // Keys borrow the input. A losing dictionary needs no payload buffer.
    for (auto v : values) {
      if (dictionary.try_emplace(v, dictionary.size()).second)
        dictionary_bytes += type.integer_bits() ? std::max<size_t>(4, v.size())
                                                : v.size() + (type.has_byte_offsets() ? 4 : 0);
      if (dictionary_bytes >= output.size()) {
        dictionary.clear();
        return best;
      }
    }
  } else if (dictionary.empty() || std::ranges::any_of(values, [&](auto v) { return !dictionary.contains(v); })) {
    return best;
  }
  EncodeIds(values, dictionary, trial);
  if (trial.size() + dictionary_bytes < output.size()) {
    if (first_page) {
      dictionary_page.reserve(dictionary_bytes);
      uint32_t next_id = 0;
      for (auto v : values) {
        if (dictionary.find(v)->second != next_id) continue;
        AppendValue(type, v, dictionary_page);
        if (++next_id == dictionary.size()) break;
      }
    }
    output.swap(trial);
    return Dictionary;
  }
  if (first_page) dictionary.clear();
  return best;
}
}  // namespace quixote::detail::parquet_write
