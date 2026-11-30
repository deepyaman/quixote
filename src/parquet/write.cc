// SPDX-License-Identifier: Apache-2.0
#include "write.h"
#include "block_codec.h"
#include "gzip_codec.h"
#include "write_values.h"
#include "utf8.h"
#include "write_metadata.h"
#include "write_delta.h"
#include "pack_valid.h"
#include "pipeline.h"
#include "query.h"
#include "decimal.h"
#include "quixote/error.h"
#include "vendor/arrow/bit_util.h"
#define ZSTD_STATIC_LINKING_ONLY
#include <zstd.h>
#include <algorithm>
#include <bit>
#include <cstring>
#include <deque>
#include <mutex>

#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
namespace quixote::detail::parquet_write {
namespace {
inline void StoreFour(const std::byte* values, unsigned mask, std::byte* output) {
  if (mask == 15) {
    std::memcpy(output, values, 32);
  } else if (mask) {
    const uint8x16x2_t data{{vld1q_u8(reinterpret_cast<const uint8_t*>(values)),
                           vld1q_u8(reinterpret_cast<const uint8_t*>(values + 16))}};
    const auto* order = permutations.bytes[mask].data();
    vst1q_u8(reinterpret_cast<uint8_t*>(output), vqtbl2q_u8(data, vld1q_u8(order)));
    vst1q_u8(reinterpret_cast<uint8_t*>(output + 16), vqtbl2q_u8(data, vld1q_u8(order + 16)));
  }
}
}

std::size_t PackFourNative(const std::byte* values, const uint8_t* validity,
    std::size_t offset, std::size_t length, std::byte* output, uint8_t* levels,
    std::size_t level_offset) {
  return PackFour<StoreFour>(values, validity, offset, length, output, levels, level_offset);
}
SelectedValues SelectFourNative(const std::byte* values, const uint8_t* validity,
    std::size_t offset, std::size_t length, std::byte* output, std::size_t capacity) {
  return SelectValuesFour<StoreFour>(values, validity, offset, length, output, capacity);
}
}
#endif

namespace quixote::detail::parquet_write {
namespace {
class Compressor {
 public:
  explicit Compressor(std::pmr::memory_resource* resource) : resource_(resource), table_(resource) {}
  Compressor(const Compressor&) = delete;
  Compressor& operator=(const Compressor&) = delete;
  ~Compressor() { ZSTD_freeCCtx(context_); }
  std::span<const std::byte> Encode(ParquetCompression codec, std::span<const std::byte> input, Bytes& output) {
    if (codec == ParquetCompression::Gzip) {
      parquet_gzip::Encode(input, table_, output);
      return output;
    }
    if (codec != ParquetCompression::Zstd) {
      parquet_block::Encode(codec, input, table_, output);
      return output;
    }
    if (!context_) context_ = ZSTD_createCCtx_advanced({Allocate, Free, this});
    if (error_) std::rethrow_exception(error_);
    if (!context_) throw std::bad_alloc();
    const auto bound = ZSTD_compressBound(input.size());
    if (output.size() < bound) output.resize(bound);
    const auto size = ZSTD_compressCCtx(context_, output.data(), output.size(), input.data(), input.size(), 1);
    if (error_) std::rethrow_exception(error_);
    if (ZSTD_isError(size)) throw EngineError(ErrorCode::Internal, ZSTD_getErrorName(size));
    return {output.data(), size};
  }
 private:
  struct alignas(std::max_align_t) Header { std::size_t size; };
  static void* Allocate(void* opaque, std::size_t size) noexcept {
    auto& self = *static_cast<Compressor*>(opaque);
    try {
      if (size > SIZE_MAX - sizeof(Header)) throw std::bad_alloc();
      auto* header = static_cast<Header*>(self.resource_->allocate(size + sizeof(Header), alignof(Header)));
      header->size = size;
      return header + 1;
    } catch (...) { if (!self.error_) self.error_ = std::current_exception(); return nullptr; }
  }
  static void Free(void* opaque, void* address) noexcept {
    if (!address) return;
    auto* header = static_cast<Header*>(address) - 1;
    static_cast<Compressor*>(opaque)->resource_->deallocate(header, header->size + sizeof(Header), alignof(Header));
  }
  std::pmr::memory_resource* resource_;
  std::pmr::vector<uint32_t> table_;
  ZSTD_CCtx* context_ = nullptr;
  std::exception_ptr error_;
};
void Varint(Bytes& bytes, uint32_t value) {
  while (value >= 128) { bytes.push_back(std::byte((value & 127) | 128)); value >>= 7; }
  bytes.push_back(std::byte(value));
}

struct Slice { Batch batch; uint64_t begin, count; };
uint64_t CopyLevels(const uint8_t* validity, uint64_t index, uint64_t length,
                    uint8_t* levels, uint64_t row) {
  uint64_t count = 0;
  while (length) {
    if (row % 8 == 0 && length >= 64) {
      uint64_t mask = UINT64_MAX;
      if (validity) {
        std::memcpy(&mask, validity + index / 8, 8);
        if constexpr (std::endian::native == std::endian::big) mask = __builtin_bswap64(mask);
        const auto shift = index % 8;
        if (shift) mask = (mask >> shift) | (uint64_t(validity[index / 8 + 8]) << (64 - shift));
      }
      count += std::popcount(mask);
      auto stored = mask;
      if constexpr (std::endian::native == std::endian::big) stored = __builtin_bswap64(stored);
      std::memcpy(levels + row / 8, &stored, 8);
      index += 64; row += 64; length -= 64;
      continue;
    }
    const auto n = std::min<uint64_t>(length, 8 - row % 8);
    unsigned mask = (1U << n) - 1;
    if (validity) {
      unsigned bits = validity[index / 8] >> (index % 8);
      if (index % 8 + n > 8) bits |= unsigned(validity[index / 8 + 1]) << (8 - index % 8);
      mask &= bits;
    }
    levels[row / 8] |= mask << (row % 8);
    count += std::popcount(mask);
    index += n; row += n; length -= n;
  }
  return count;
}
struct PageCursor {
  std::span<const Slice> slices;
  std::size_t column, slice_index;
  uint64_t slice_offset, remaining;
  Type type;
  template<class Word, bool Decimal> void Read(std::span<std::byte> output) {
    while (!output.empty()) {
      if (!remaining || slice_index == slices.size())
        throw EngineError(ErrorCode::Internal, "Parquet selected values exhausted");
      const auto& slice = slices[slice_index];
      const auto& input = Columns(slice.batch)[column];
      const auto index = input.offset + slice.begin + slice_offset;
      auto length = std::min(remaining, slice.count - slice_offset);
      const auto source_width = Decimal ? (input.value_width ? input.value_width : 16) : sizeof(Word);
      const auto* values = input.values.data() + index * source_width;
      const auto* validity = input.validity.size() ? reinterpret_cast<const uint8_t*>(input.validity.data()) : nullptr;
      uint64_t count = 0;
      if constexpr (Decimal) {
        length = std::min(length, uint64_t(output.size() / sizeof(Word)));
        bool invalid = false;
        auto pack = [&]<class Source>() {
          for (uint64_t i = 0; i < length; ++i) {
            if (!validity || bits::GetBit(validity, index + i)) {
              Source source;
              std::memcpy(&source, values + i * sizeof(Source), sizeof(Source));
              const Int128 value = source;
              invalid |= !FitsDecimal(value, type);
              const auto word = static_cast<Word>(value);
              std::memcpy(output.data() + count * sizeof(Word), &word, sizeof(Word));
              ++count;
            }
          }
        };
        if (source_width == 4) pack.template operator()<int32_t>();
        else if (source_width == 8) pack.template operator()<int64_t>();
        else pack.template operator()<Int128>();
        if (invalid) throw EngineError(ErrorCode::Invalid, "Parquet decimal value exceeds its precision");
      } else if constexpr (sizeof(Word) == 8) {
        const auto selected = SelectValuesNative(values, validity, index, length,
            output.data(), output.size() / sizeof(Word));
        count = selected.values;
        length = selected.rows;
      } else {
        length = std::min(length, uint64_t(output.size() / sizeof(Word)));
        for (uint64_t i = 0; i < length; ++i) {
          if (!validity || bits::GetBit(validity, index + i)) {
            std::memcpy(output.data() + count * sizeof(Word), values + i * sizeof(Word), sizeof(Word));
            ++count;
          }
        }
      }
      output = output.subspan(count * sizeof(Word));
      remaining -= length; slice_offset += length;
      if (slice_offset == slice.count) { ++slice_index; slice_offset = 0; }
    }
  }
};
class ColumnEncoder {
 public:
  explicit ColumnEncoder(std::pmr::memory_resource* resource)
      : chunk(resource),
        raw_(resource),
        levels_(resource),
        encoded_(resource),
        compressor_(resource),
        dictionary_(resource) {}
  void Start(std::size_t index) {
    dictionary_.clear();
    dictionary_bytes = 0;
    minimum.reset();
    maximum.reset();
    null_count = 0;
    column_index = index; ready = false; uncompressed = 0; encodings = 0;
    column_rows_ = slice_index_ = slice_offset_ = 0;
  }
  bool Encode(std::span<const Slice> slices, uint64_t rows, const Schema& schema, const ParquetWriteOptions& options) {
    const auto type = schema.fields[*column_index].type;
    if (type == Type::Boolean)
      return EncodeBooleans(slices, rows, schema.fields[*column_index].nullable, options);
    if (type == Type::Int32 || type == Type::Float64 || type.has_byte_offsets() || type.id() == TypeId::Timestamp)
      return EncodeDictionaryOrDelta(slices, rows, schema.fields[*column_index], options);
    if (type.id() == TypeId::Decimal128) {
      if (type.precision() <= 9) return EncodeValues<uint32_t, true>(slices, rows, schema, options);
      if (type.precision() <= 18) return EncodeValues<uint64_t, true>(slices, rows, schema, options);
      return EncodeValues<UInt128>(slices, rows, schema, options);
    }
    return type == Type::Date32 ? EncodeValues<uint32_t>(slices, rows, schema, options)
                                : EncodeValues<uint64_t>(slices, rows, schema, options);
  }
  template <class Word, bool Decimal = false>
  bool EncodeValues(std::span<const Slice> slices, uint64_t rows, const Schema& schema, const ParquetWriteOptions& options) {
    const auto count = std::min<uint64_t>(options.page_rows, rows - column_rows_);
    const auto& field = schema.fields[*column_index];
    const bool nullable = field.nullable;
    const auto level_prefix = StartLevels(count, nullable);
    uint64_t row = 0, valid_rows = 0;
    std::span<const std::byte> input;
    ValueEncoding encoding = Plain;
    bool selected = false;
    if constexpr (sizeof(Word) <= 8) {
      if (nullable || Decimal) {
        auto next_slice = slice_index_;
        auto next_offset = slice_offset_;
        auto* levels = nullable ? reinterpret_cast<uint8_t*>(levels_.data()) + level_prefix : nullptr;
        while (row < count) {
          const auto& slice = slices[next_slice];
          const auto& column = Columns(slice.batch)[*column_index];
          const auto index = column.offset + slice.begin + next_offset;
          const auto length = std::min(count - row, slice.count - next_offset);
          valid_rows += nullable ? CopyLevels(column.validity.size() ? reinterpret_cast<const uint8_t*>(column.validity.data()) : nullptr,
                                               index, length, levels, row) : length;
          row += length; next_offset += length;
          if (next_offset == slice.count) { ++next_slice; next_offset = 0; }
        }
        PageCursor cursor{slices, *column_index, slice_index_, slice_offset_, count, field.type};
        auto read = +[](void* opaque, std::span<std::byte> output) {
          static_cast<PageCursor*>(opaque)->Read<Word, Decimal>(output);
        };
        if (TryEncodeDelta(valid_rows, sizeof(Word) * 8, &cursor, read, encoded_)) {
          encoding = Delta;
        } else {
          // A rejected trial may have consumed a prefix; replay only for PLAIN.
          cursor = {slices, *column_index, slice_index_, slice_offset_, count, field.type};
          raw_.resize(valid_rows * sizeof(Word));
          cursor.Read<Word, Decimal>(raw_);
          input = raw_;
        }
        slice_index_ = next_slice; slice_offset_ = next_offset;
        selected = true;
      }
    }
    if constexpr (sizeof(Word) <= 8 && std::endian::native == std::endian::little) {
      if (!selected && !nullable) {
      const auto& slice = slices[slice_index_];
      if (count <= slice.count - slice_offset_) {
        const auto& column = Columns(slice.batch)[*column_index];
        const auto index = column.offset + slice.begin + slice_offset_;
        // The row group's batch leases remain live through chunk publication.
        input = {column.values.data() + index * sizeof(Word), count * sizeof(Word)};
        row = valid_rows = count;
        slice_offset_ += count;
        if (slice_offset_ == slice.count) { ++slice_index_; slice_offset_ = 0; }
      }
      }
    }
    const bool borrowed = !input.empty();
    if (!borrowed && !selected) raw_.resize(count * sizeof(Word));
    while (row < count) {
      const auto& slice = slices[slice_index_];
      const auto& column = Columns(slice.batch)[*column_index];
      const auto index = column.offset + slice.begin + slice_offset_;
      const auto length = std::min(count - row, slice.count - slice_offset_);
      const auto* values = column.values.data() + index * sizeof(Word);
      if (!nullable) {
        std::memcpy(raw_.data() + valid_rows * sizeof(Word), values, length * sizeof(Word));
        valid_rows += length;
      } else {
        const auto* validity = reinterpret_cast<const uint8_t*>(column.validity.data());
        auto* levels = reinterpret_cast<uint8_t*>(levels_.data()) + level_prefix;
        if constexpr (sizeof(Word) == 8) {
          valid_rows += PackNative(values, column.validity.size() ? validity : nullptr,
              index, length, raw_.data() + valid_rows * sizeof(Word), levels, row);
        } else {
          for (uint64_t i = 0; i < length; ++i) {
            if (!column.validity.size() || bits::GetBit(validity, index + i)) {
              bits::SetBitTo(levels, row + i, true);
              std::memcpy(raw_.data() + valid_rows * sizeof(Word), values + i * sizeof(Word), sizeof(Word));
              ++valid_rows;
            }
          }
        }
      }
      row += length; slice_offset_ += length;
      if (slice_offset_ == slice.count) { ++slice_index_; slice_offset_ = 0; }
    }
    if (!borrowed && !selected) {
      raw_.resize(valid_rows * sizeof(Word));
      input = raw_;
    }
    if constexpr (sizeof(Word) <= 8) {
      if (!selected && TryEncodeDelta(input, sizeof(Word) * 8, encoded_) &&
          (options.compression != ParquetCompression::Zstd || borrowed ||
           ZSTD_compressBound(encoded_.size()) <= raw_.capacity()))
        encoding = Delta;
    }
    // Decimal FIXED bytes are big-endian; Parquet integer words are little-endian.
    if constexpr ((sizeof(Word) == 16) == (std::endian::native == std::endian::little)) {
      for (uint64_t i = 0; encoding == Plain && i < valid_rows; ++i) {
        auto* value = raw_.data() + i * sizeof(Word);
        std::reverse(value, value + sizeof(Word));
      }
    }
    std::span<const std::byte> values = encoding == Delta ? std::span<const std::byte>(encoded_) : input;
    return FinishPage(rows, count, valid_rows, encoding, values, options.compression,
                      encoding == Delta ? raw_ : encoded_);
  }
  std::optional<std::size_t> column_index;
  bool ready = false;
  int64_t uncompressed = 0, dictionary_bytes = 0;
  uint8_t encodings = 0;
  ByteBuffer chunk;
  // Views borrow row-group slices until Write copies both bounds into the footer summary.
  std::optional<std::string_view> minimum, maximum;
  int64_t null_count = 0;

 private:
  size_t StartLevels(size_t count, bool nullable) {
    levels_.clear();
    if (nullable) {
      const auto groups = (count + 7) / 8;
      Varint(levels_, (groups << 1) | 1);
      const auto prefix = levels_.size();
      levels_.resize(prefix + groups, std::byte{0});
    }
    return nullable ? levels_.size() - (count + 7) / 8 : 0;
  }

  bool EncodeBooleans(std::span<const Slice> slices, uint64_t rows, bool nullable,
                      const ParquetWriteOptions& options) {
    const auto count = std::min<uint64_t>(options.page_rows, rows - column_rows_);
    const auto prefix = StartLevels(count, nullable);
    raw_.assign((count + 7) / 8, std::byte{0});
    auto* packed = reinterpret_cast<uint8_t*>(raw_.data());
    uint64_t row = 0, present = 0;
    while (row < count) {
      const auto& slice = slices[slice_index_];
      const auto& column = Columns(slice.batch)[*column_index];
      const auto index = column.offset + slice.begin + slice_offset_;
      const auto length = std::min(count - row, slice.count - slice_offset_);
      const auto* values = reinterpret_cast<const uint8_t*>(column.values.data());
      const auto* validity = reinterpret_cast<const uint8_t*>(column.validity.data());
      for (uint64_t i = 0; i < length; ++i) {
        if (nullable && column.validity.size() && !bits::GetBit(validity, index + i)) continue;
        if (nullable) levels_[prefix + (row + i) / 8] |= std::byte(1U << ((row + i) % 8));
        bits::SetBitTo(packed, present++, bits::GetBit(values, index + i));
      }
      row += length;
      slice_offset_ += length;
      if (slice_offset_ == slice.count) { ++slice_index_; slice_offset_ = 0; }
    }
    raw_.resize((present + 7) / 8);
    return FinishPage(rows, count, present, Plain, raw_, options.compression, encoded_);
  }

  bool EncodeDictionaryOrDelta(std::span<const Slice> slices, uint64_t rows, const Field& field,
                               const ParquetWriteOptions& options) {
    const auto count = std::min<uint64_t>(options.page_rows, rows - column_rows_);
    const bool nullable = field.nullable;
    const auto level_prefix = StartLevels(count, nullable);
    size_t row = 0, valid_rows = 0;
    std::pmr::vector<std::string_view> values(raw_.get_allocator().resource());
    while (row < count) {
      const auto& slice = slices[slice_index_];
      const auto& column = Columns(slice.batch)[*column_index];
      auto index = column.offset + slice.begin + slice_offset_;
      StringValue value;
      if (field.type.has_byte_offsets())
        value = StringAt(column, slice.begin + slice_offset_);
      else if (!column.validity.size() ||
               bits::GetBit(reinterpret_cast<const uint8_t*>(column.validity.data()), index)) {
        auto width = ValueBitWidth(field.type) / 8;
        value =
            std::string_view(reinterpret_cast<const char*>(column.values.data()) + index * width, width);
      }
      if (value) {
        if (nullable) levels_[level_prefix + row / 8] |= std::byte(1u << (row % 8));
        values.push_back(*value);
        ++valid_rows;
      }
      ++row;
      if (++slice_offset_ == slice.count) {
        ++slice_index_;
        slice_offset_ = 0;
      }
    }
    if (field.type == Type::Binary() || field.type.id() == TypeId::Timestamp) {
      null_count += count - valid_rows;
      auto less = [type = field.type](std::string_view a, std::string_view b) {
        if (type == Type::Binary()) return a < b;
        int64_t x, y;
        std::memcpy(&x, a.data(), sizeof(x));
        std::memcpy(&y, b.data(), sizeof(y));
        return x < y;
      };
      for (auto value : values) {
        if (!minimum || less(value, *minimum)) minimum = value;
        if (!maximum || less(*maximum, value)) maximum = value;
      }
    }
    Bytes dictionary(raw_.get_allocator().resource());
    auto encoding = EncodePageValues(field.type, values, !column_rows_, dictionary_, dictionary, raw_);
    if (!dictionary.empty()) {
      std::span<const std::byte> payload = dictionary;
      if (options.compression != ParquetCompression::Uncompressed)
        payload = compressor_.Encode(options.compression, dictionary, encoded_);
      if (payload.size() > INT32_MAX)
        throw EngineError(ErrorCode::ResourceLimit, "encoded Parquet dictionary exceeds format limit");
      AppendDictionaryHeader(chunk, dictionary_.size(), dictionary.size(), payload.size());
      uncompressed += chunk.size() + dictionary.size();
      chunk.Append(payload);
      dictionary_bytes = chunk.size();
      encodings |= Plain;
    }
    return FinishPage(rows, count, valid_rows, encoding, raw_, options.compression, encoded_);
  }

  bool FinishPage(uint64_t rows, size_t count, size_t valid_rows, ValueEncoding encoding,
                  std::span<const std::byte> values, ParquetCompression compression, Bytes& scratch) {
    if (values.size() > size_t(INT32_MAX) - levels_.size())
      throw EngineError(ErrorCode::ResourceLimit, "Parquet data page exceeds format size limit");
    const auto raw_values = values.size();
    bool compressed = false;
    if (compression != ParquetCompression::Uncompressed && !values.empty()) {
      // Delta consumed the native words. Reuse their owned buffer for compression.
      auto encoded = compressor_.Encode(compression, values, scratch);
      if (encoded.size() < values.size()) { values = encoded; compressed = true; }
    }
    const auto before = chunk.size();
    AppendPageHeader(chunk, count, count - valid_rows, levels_.size(), raw_values, values.size(), compressed, encoding);
    uncompressed += chunk.size() - before + levels_.size() + raw_values;
    encodings |= encoding;
    chunk.Append(levels_);
    chunk.Append(values);
    column_rows_ += count;
    return column_rows_ == rows;
  }
  Bytes raw_, levels_, encoded_;
  Compressor compressor_;
  WriteDictionary dictionary_;
  uint64_t column_rows_ = 0, slice_offset_ = 0;
  std::size_t slice_index_ = 0;
};

class Writer final : public QuerySink {
 public:
  Writer(std::shared_ptr<BudgetResource> resource, Schema schema,
         std::shared_ptr<WriteFile> file, ParquetWriteOptions options, std::size_t preparations)
      : resource_(std::move(resource)), schema_(std::move(schema)), file_(std::move(file)), options_(options),
        slices_(resource_.get()), group_rows_(resource_.get()), summaries_(resource_.get()), encoders_(resource_.get()) {
    for (std::size_t i = 0; i < preparations; ++i) encoders_.emplace_back(resource_.get());
  }
  InvokeResult Prepare(QueryState& query, OutputState& output, std::size_t index) override {
    if (cancelled_) return InvokeResult::Cancelled;
    std::unique_lock lock(mutex_);
    if (phase_ == Phase::Finished) return InvokeResult::Finished;
    if (phase_ == Phase::Footer) return InvokeResult::Waiting;
    if (phase_ == Phase::Collect) {
      if (index) return InvokeResult::Waiting;
      if (rows_ == options_.row_group_rows || (eof_ && rows_)) {
        next_column_ = next_write_ = 0; phase_ = Phase::Encode;
        lock.unlock(); query.Wake(); return InvokeResult::Ready;
      }
      bool pulled = false;
      if (!carry_ && !eof_) {
        std::lock_guard output_lock(output.mutex);
        if (output.batch) { carry_ = std::move(output.batch); output.batch.reset(); pulled = true; }
        else eof_ = output.finished;
      }
      if (!carry_ && !eof_) return InvokeResult::Waiting;
      if (carry_) {
        const auto count = std::min<uint64_t>(options_.row_group_rows - rows_, carry_->num_rows() - carry_offset_);
        slices_.push_back({*carry_, carry_offset_, count}); rows_ += count; carry_offset_ += count;
        if (carry_offset_ == carry_->num_rows()) { carry_.reset(); carry_offset_ = 0; }
        lock.unlock(); if (pulled) query.Wake(); return InvokeResult::Ready;
      }
      if (rows_) return InvokeResult::Ready;
      phase_ = Phase::Footer;
      lock.unlock();
      AppendFooter(encoders_[0].chunk, schema_, options_.compression, group_rows_, summaries_);
      lock.lock(); footer_ready_ = true; phase_ = Phase::Finished; lock.unlock();
      query.Wake(); return InvokeResult::Finished;
    }
    auto& encoder = encoders_[index];
    if (encoder.ready) return InvokeResult::Waiting;
    if (!encoder.column_index) {
      if (next_column_ == schema_.fields.size()) return InvokeResult::Waiting;
      encoder.Start(next_column_++);
    }
    lock.unlock();
    const bool ready = encoder.Encode(slices_, rows_, schema_, options_);
    if (!ready) return InvokeResult::Ready;
    lock.lock(); encoder.ready = true; lock.unlock();
    // Publishing ends every access to group/encoder storage in this invocation.
    query.Wake(); return InvokeResult::Waiting;
  }
  InvokeResult Write(QueryState& query, std::size_t index) override {
    if (written_) return InvokeResult::Finished;
    std::shared_ptr<Chunk> chunk;
    {
      std::lock_guard lock(mutex_);
      if (phase_ == Phase::Finished && footer_ready_) {
        chunk = TakeChunk(encoders_[0].chunk, true); footer_ready_ = false;
      } else if (phase_ == Phase::Encode) {
        auto found = std::find_if(encoders_.begin(), encoders_.end(), [&](const ColumnEncoder& encoder) {
          return encoder.ready && encoder.column_index == next_write_;
        });
        if (found == encoders_.end()) return InvokeResult::Waiting;
        ColumnSummary summary{offset_, static_cast<int64_t>(found->chunk.size()),
                                    found->uncompressed, found->encodings, found->dictionary_bytes, found->null_count,
                                    std::pmr::string(resource_.get()), std::pmr::string(resource_.get())};
        if (found->minimum) {
          summary.lower.assign(*found->minimum);
          summary.upper.assign(*found->maximum);
          if constexpr (std::endian::native == std::endian::big) {
            if (schema_.fields[next_write_].type.id() == TypeId::Timestamp) {
              std::ranges::reverse(summary.lower);
              std::ranges::reverse(summary.upper);
            }
          }
        }
        chunk = TakeChunk(found->chunk, false);
        summaries_.push_back(std::move(summary)); found->column_index.reset(); found->ready = false;
        if (++next_write_ == schema_.fields.size()) {
          group_rows_.push_back(rows_); slices_.clear(); rows_ = 0; phase_ = Phase::Collect;
        }
      } else return InvokeResult::Waiting;
    }
    query.StartIO(index, [this, chunk = std::move(chunk), &query] {
      if (!started_) { file_->Write(std::as_bytes(std::span("PAR1", 4))); started_ = true; }
      file_->Write(chunk->bytes.view());
      if (chunk->final) { file_->Finish(); written_ = true; }
      query.Wake();
    });
    query.Wake(); return InvokeResult::Waiting;
  }
  void RequestCancel() noexcept override { cancelled_ = true; file_->RequestCancel(); }
 private:
  struct Chunk { ByteBuffer bytes; bool final; Chunk(ByteBuffer value, bool last) : bytes(std::move(value)), final(last) {} };
  enum class Phase { Collect, Encode, Footer, Finished };
  std::shared_ptr<Chunk> TakeChunk(ByteBuffer& bytes, bool final) {
    if (bytes.size() > uint64_t(INT64_MAX - offset_))
      throw EngineError(ErrorCode::ResourceLimit, "Parquet file exceeds format size limit");
    offset_ += bytes.size();
    return std::allocate_shared<Chunk>(ResourceAllocator<Chunk>(resource_), std::move(bytes), final);
  }
  std::shared_ptr<BudgetResource> resource_;
  Schema schema_;
  std::shared_ptr<WriteFile> file_;
  ParquetWriteOptions options_;
  std::pmr::vector<Slice> slices_;
  std::pmr::vector<int64_t> group_rows_;
  std::pmr::vector<ColumnSummary> summaries_;
  std::pmr::deque<ColumnEncoder> encoders_;
  std::optional<Batch> carry_;
  uint64_t carry_offset_ = 0, rows_ = 0;
  std::size_t next_column_ = 0, next_write_ = 0;
  int64_t offset_ = 4;
  Phase phase_ = Phase::Collect;
  bool eof_ = false, footer_ready_ = false, started_ = false, written_ = false;
  std::atomic<bool> cancelled_{false};
  std::mutex mutex_;
};
}

SinkExecution StartWrite(const Query& query, std::shared_ptr<WriteFile> file,
                         ParquetWriteOptions options, ExecutionOptions execution) {
  const auto& schema = QueryAccess::OutputSchema(query);
  if (!file || schema.fields.empty() || schema.fields.size() >= INT32_MAX || !options.row_group_rows ||
      options.row_group_rows > INT32_MAX || !options.page_rows || options.page_rows > options.row_group_rows ||
      options.page_rows > INT32_MAX / 17 ||
      (options.compression != ParquetCompression::Zstd && options.compression != ParquetCompression::Snappy &&
       options.compression != ParquetCompression::Lz4Raw && options.compression != ParquetCompression::Gzip &&
       options.compression != ParquetCompression::Uncompressed))
    throw EngineError(ErrorCode::Invalid, "invalid Parquet writer options or schema");
  return QueryAccess::StartSink(query, [file = std::move(file), options](const Schema& schema, std::shared_ptr<QueryBudget> budget, std::size_t preparations) {
    auto resource = std::make_shared<BudgetResource>(budget);
    return std::allocate_shared<Writer>(ResourceAllocator<Writer>(resource), resource, schema, file, options, preparations);
  }, schema.fields.size(), execution);
}
}  // namespace quixote::detail::parquet_write

namespace quixote {
void WriteParquet(const Query& query, const std::string& path, ParquetWriteOptions options, ExecutionOptions execution) {
  using namespace detail::parquet_write;
  StartWrite(query, OpenWriteFile(path, options.overwrite), options, execution).Finish();
}
}  // namespace quixote
