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
    for (auto v : values) {
      lengths.push_back(v.size());
      prefixes.push_back(std::mismatch(v.begin(), v.end(), previous.begin(), previous.end()).first -
                         v.begin());
      previous = v;
    }
    EncodeDelta(std::as_bytes(std::span(lengths)), 32, trial);
    for (auto v : values) {
      const auto bytes = std::as_bytes(std::span(v));
      trial.insert(trial.end(), bytes.begin(), bytes.end());
    }
    if (trial.size() < output.size()) {
      output.swap(trial);
      best = DeltaLength;
    }
    EncodeDelta(std::as_bytes(std::span(prefixes)), 32, trial);
    for (size_t i = 0; i < lengths.size(); ++i) lengths[i] -= prefixes[i];
    Bytes suffix_lengths(resource);
    EncodeDelta(std::as_bytes(std::span(lengths)), 32, suffix_lengths);
    trial.insert(trial.end(), suffix_lengths.begin(), suffix_lengths.end());
    for (size_t i = 0; i < values.size(); ++i) {
      auto bytes = std::as_bytes(std::span(values[i].substr(prefixes[i])));
      trial.insert(trial.end(), bytes.begin(), bytes.end());
    }
    if (trial.size() < output.size()) {
      output.swap(trial);
      best = DeltaBytes;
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
