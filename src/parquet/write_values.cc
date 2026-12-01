// SPDX-License-Identifier: Apache-2.0
#include "write_values.h"
#include "write_delta.h"
#include <bit>

namespace quixote::detail::parquet_write {
namespace {
void AppendValue(Type type, std::string_view value, Bytes& out) {
  if (value.size() + 4 > size_t(INT32_MAX) - out.size())
    throw EngineError(ErrorCode::ResourceLimit, "Parquet page exceeds format limit");
  if (type.has_byte_offsets()) {
    uint32_t size = value.size();
    for (unsigned shift = 0; shift < 32; shift += 8) out.push_back(std::byte(size >> shift));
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
                               WriteDictionary& dictionary, Bytes& dictionary_page, Bytes& output) {
  auto* resource = output.get_allocator().resource();
  ValueEncoding best = Plain;
  output.clear();
  dictionary_page.clear();
  for (auto value : values) AppendValue(type, value, output);
  if (values.empty()) return best;
  Bytes trial(resource);
  if (type == Type::Int32) {
    if constexpr (std::endian::native == std::endian::little) {
      if (TryEncodeDelta(output, 32, trial)) {
        output.swap(trial);
        best = Delta;
      }
    }
  } else if (type.has_byte_offsets()) {
    std::pmr::vector<int32_t> lengths(resource), prefixes(resource);
    std::string_view previous;
    size_t data_size = 0, prefix_size = 0;
    lengths.reserve(values.size());
    prefixes.reserve(values.size());
    for (auto v : values) {
      lengths.push_back(v.size());
      const auto prefix = std::mismatch(v.begin(), v.end(), previous.begin(), previous.end()).first - v.begin();
      prefixes.push_back(prefix);
      data_size += v.size();
      prefix_size += prefix;
      previous = v;
    }
    EncodeDelta(std::as_bytes(std::span(lengths)), 32, trial);
    size_t best_size = output.size();
    if (trial.size() + data_size < best_size) {
      best = DeltaLength;
      best_size = trial.size() + data_size;
      output.swap(trial);
    }
    for (size_t i = 0; i < lengths.size(); ++i) lengths[i] -= prefixes[i];
    EncodeDelta(std::as_bytes(std::span(prefixes)), 32, trial);
    Bytes suffix_lengths(resource);
    EncodeDelta(std::as_bytes(std::span(lengths)), 32, suffix_lengths);
    const auto suffix_size = trial.size() + suffix_lengths.size() + (data_size - prefix_size);
    if (suffix_size < best_size) {
      best = DeltaBytes;
      best_size = suffix_size;
      output.swap(trial);
      output.insert(output.end(), suffix_lengths.begin(), suffix_lengths.end());
    }
    // Both delta payload sizes are known from their length streams. Copy the
    // selected string bytes once, directly after the winning page header.
    if (best != Plain) {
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
  if (first_page) {
    for (auto v : values) {
      if (dictionary.try_emplace(v, dictionary.size()).second) AppendValue(type, v, dictionary_page);
      if (dictionary_page.size() >= output.size()) break;
    }
    if (dictionary_page.size() >= output.size()) {
      dictionary.clear();
      dictionary_page.clear();
      return best;
    }
  }
  if (dictionary.empty() ||
      std::any_of(values.begin(), values.end(), [&](auto v) { return !dictionary.contains(v); }))
    return best;
  EncodeIds(values, dictionary, trial);
  if (trial.size() + dictionary_page.size() < output.size()) {
    output.swap(trial);
    return Dictionary;
  }
  if (first_page) {
    dictionary.clear();
    dictionary_page.clear();
  }
  return best;
}
}  // namespace quixote::detail::parquet_write
