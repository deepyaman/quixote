// SPDX-License-Identifier: Apache-2.0
#include "simd_filter.h"
#include "check.h"
#include "string_ops.h"
#include "group_hash.h"
#include "group_probe.h"
#if defined(QUIXOTE_TEST_SIMD_PARQUET)
#include "parquet/rle.h"
#if defined(QUIXOTE_TEST_DICTIONARY_AVX2)
#include "parquet/rle_avx2.h"
#endif
#endif
#include <array>
#include <bit>
#include <cstring>
#include <limits>
#include <sys/mman.h>
#include <unistd.h>

using namespace quixote::detail;

class GuardPage {
 public:
  GuardPage() : size_(sysconf(_SC_PAGESIZE)) {
    auto* mapping = mmap(nullptr, 2 * size_, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    CHECK(mapping != MAP_FAILED);
    end = static_cast<std::byte*>(mapping) + size_;
    CHECK(mprotect(end, size_, PROT_NONE) == 0);
  }
  ~GuardPage() { munmap(end - size_, 2 * size_); }
  std::byte* end;
 private:
  size_t size_;
};

void CheckLiteralSearch() {
  GuardPage page;
  const auto search = NativeLiteralSearch();
  for (size_t length = 0; length <= 98; ++length) {
    auto* begin = reinterpret_cast<char*>(page.end) - length;
    std::string_view text(begin, length);
    for (size_t position = 0; position <= length; ++position) {
      std::memset(begin, 'a', length);
      if (position < length) begin[position] = 'b';
      for (std::string_view needle : {"", "b", "ba", "aba", "aaaaabaaaa", "aaaab"}) {
        CHECK(search(text, needle) == text.find(needle));
      }
    }
  }
}

template <class T> void CheckFilters() {
  GuardPage data, bits, indices;
  constexpr T low = std::numeric_limits<T>::min(), high = std::numeric_limits<T>::max();
  constexpr std::array<T, 8> values{0, low, high, -1, 9, 1, 7, -13};
  for (unsigned n = 0; n <= 257; ++n) {
    for (unsigned skew : {0U, unsigned(sizeof(T)-1)}) {
      auto* output = indices.end - n * 4 - (skew ? 3 : 0);
      auto index_at = [&](unsigned i) {
        uint32_t value;
        std::memcpy(&value, output + i * 4, 4);
        return value;
      };
      auto* input = data.end - n * sizeof(T) - skew;
      for (unsigned i = 0; i < n; ++i)
        std::memcpy(input + i * sizeof(T), &values[i % 8], sizeof(T));
      for (unsigned offset = 0; offset < 16; ++offset) {
        auto bytes = (offset + n + 7) / 8;
        auto* valid = reinterpret_cast<uint8_t*>(bits.end) - bytes;
        for (auto pattern : {0xff, 0x00, 0x96, -1}) {
          std::memset(valid, pattern, bytes);
          if constexpr (sizeof(T) == 8) {
            for (bool less : {false, true}) {
              auto actual = SelectInt64(input, n, 0, less, output, pattern < 0 ? nullptr : valid, offset);
              unsigned expected = 0;
              for (unsigned i = 0; i < n; ++i) {
                const auto v = values[i % 8];
                if ((less ? v < 0 : v == 0) && (pattern < 0 || ((pattern >> ((offset+i)%8)) & 1))) {
                  CHECK(expected < actual && index_at(expected) == i);
                  ++expected;
                }
              }
              CHECK(actual == expected);
            }
          }
          for (auto [lo, hi] : {std::pair<T,T>{low,high}, {low,low}, {high,high}, {-1,7}, {1,0}}) {
            RangeColumn column{input, pattern < 0 ? nullptr : valid, offset, sizeof(T), lo, hi};
            auto actual = SelectRanges({&column,1}, n, output);
            unsigned expected = 0;
            for (unsigned i = 0; i < n; ++i) {
              auto v = values[i % 8];
              if (lo <= v && v <= hi && (pattern < 0 || ((pattern >> ((offset+i)%8)) & 1))) {
                CHECK(expected < actual && index_at(expected) == i);
                ++expected;
              }
            }
            CHECK(actual == expected);
          }
        }
      }
    }
  }
}
template<class T> void CheckPairMasks() {
  GuardPage a, b;
  for (unsigned n = 0; n <= 64; ++n) {
    auto* lhs = a.end - sizeof(T) * n;
    auto* rhs = b.end - sizeof(T) * n;
    uint64_t equal = 0, less = 0, members = 0;
    for (unsigned i = 0; i < n; ++i) {
      T x = i % 5 == 0 ? std::numeric_limits<T>::min() : i % 3;
      T y = i % 7 == 0 ? std::numeric_limits<T>::max() : 1;
      std::memcpy(lhs + sizeof(T)*i, &x, sizeof(T));
      std::memcpy(rhs + sizeof(T)*i, &y, sizeof(T));
      equal |= uint64_t(x == y) << i;
      less |= uint64_t(x < y) << i;
    }
    CHECK(PairMask(lhs, rhs, sizeof(T), n, false) == equal);
    CHECK(PairMask(lhs, rhs, sizeof(T), n, true) == less);
    if constexpr (sizeof(T) == 4) {
      for (unsigned i = 0; i < n; ++i) {
        int32_t id = i % 33 - 1;
        std::memcpy(lhs + 4*i, &id, 4);
        members |= uint64_t(id == 31 || id == 0) << i;
      }
      const uint32_t small = 0x80000001u;
      CHECK(DictionaryMask(lhs, n, {&small, 1}) == members);
      const uint32_t words[]{0x80000000u, 1, 0, 0x10};
      members = 0;
      for (unsigned i = 0; i < n; ++i) {
        constexpr uint32_t ids[]{UINT32_MAX, 0, 31, 32, 64, 100, 99};
        const auto id = ids[i % 7];
        std::memcpy(lhs + 4*i, &id, 4);
        members |= uint64_t(id == 31 || id == 32 || id == 100) << i;
      }
      CHECK(DictionaryMask(lhs, n, words) == members);
#if defined(QUIXOTE_TEST_SIMD_PARQUET)
      auto* ids = reinterpret_cast<uint32_t*>(lhs);
      for (unsigned i = 0; i < n; ++i) ids[i] = i % 13;
      CHECK(parquet_scan::DictionaryIdsValid({ids, n}, 13));
      for (unsigned i = 0; i < n; ++i) {
        ids[i] = i % 2 ? UINT32_MAX : 13;
        CHECK(!parquet_scan::DictionaryIdsValid({ids, n}, 13));
        ids[i] = i % 13;
      }
#endif
    }
  }
}

void CheckProducts() {
  GuardPage a, b, output;
  auto* products = reinterpret_cast<int64_t*>(output.end) - 4;
  for (unsigned aw : {4U, 8U}) for (unsigned bw : {4U, 8U}) {
    const std::array<int64_t,4> left{INT32_MIN, INT32_MAX, -13, 27};
    const std::array<int64_t,4> right{INT32_MAX, INT32_MIN, -21, -17};
    for (unsigned skew : {0U, 1U}) {
      auto* lhs = a.end - 4 * aw - skew;
      auto* rhs = b.end - 4 * bw - skew;
      for (int i = 0; i < 4; ++i) {
        std::memcpy(lhs + i*aw, &left[i], aw);
        std::memcpy(rhs + i*bw, &right[i], bw);
      }
      CHECK(NarrowProducts(lhs,aw,rhs,bw,false,0,products));
      for (int i = 0; i < 4; ++i) CHECK(products[i] == left[i]*right[i]);
      CHECK(NarrowProducts(lhs,aw,rhs,bw,true,-1,products));
      for (int i = 0; i < 4; ++i) CHECK(products[i] == left[i]*(-1-right[i]));
      CHECK(!NarrowProducts(lhs,aw,rhs,bw,true,1,products));
      if (aw == 8) {
        const int64_t wide = INT64_MAX;
        std::memcpy(lhs, &wide, 8);
        CHECK(!NarrowProducts(lhs,aw,rhs,bw,false,0,products));
      }
    }
  }
}

void CheckGroupHashes() {
  GuardPage data, output;
  for (unsigned n = 0; n <= 257; ++n) {
    auto* keys = reinterpret_cast<int64_t*>(data.end) - n;
    auto* hashes = reinterpret_cast<uint32_t*>(output.end) - n;
    for (unsigned i = 0; i < n; ++i)
      keys[i] = std::bit_cast<int64_t>(0x92348765fedcba09ULL * i);
    HashGroupKeys(keys, n, hashes);
    for (unsigned i = 0; i < n; ++i) CHECK(hashes[i] == HashNumericGroupKey(keys[i], true));
    std::array<uint32_t, 32> slots{};
    for (size_t i = 0; i < slots.size(); ++i) slots[i] = i == 3 ? 0 : 40000 - i;
    // The probe overwrites hashes in place, including a tail at the guard page.
    ProbeGroupSlots(slots.data(), slots.size() - 1, hashes, n);
    for (unsigned i = 0; i < n; ++i)
      CHECK(hashes[i] == slots[HashNumericGroupKey(keys[i], true) & 31]);
  }
}

#if defined(QUIXOTE_TEST_SIMD_PARQUET)
void CheckPackedIndices() {
  GuardPage input, output;
  for (unsigned n = 0; n <= 257; ++n) {
    auto* values = reinterpret_cast<uint32_t*>(output.end) - n;
    for (unsigned width : {4U, 6U, 8U, 12U, 16U}) {
      const auto groups = (n + 7) / 8;
      const auto bytes = groups * width + 1;
      auto* encoded = reinterpret_cast<uint8_t*>(input.end) - bytes;
      encoded[0] = groups * 2 + 1;
      std::memset(encoded + 1, 0, groups * width);
      for (unsigned i = 0; i < groups * 8; ++i) {
        for (unsigned b = 0; b < width; ++b) {
          const auto bit = i * width + b;
          encoded[1 + bit / 8] |= ((i * 739 >> b) & 1) << (bit % 8);
        }
      }
      parquet_scan::RleDecoder decoder;
      decoder.Reset({encoded, bytes}, width);
      decoder.Read({values, n});
      const auto mask = (1U << width) - 1;
      for (unsigned i = 0; i < n; ++i) CHECK(values[i] == ((i * 739) & mask));
    }
  }
}
#endif

#if defined(QUIXOTE_TEST_DICTIONARY_AVX2)
void CheckDictionaryGathers() {
  if (!__builtin_cpu_supports("avx2")) return;
  GuardPage dictionary, indices, output;
  for (unsigned width : {4U, 8U}) {
    for (unsigned skew : {0U, 1U}) {
      auto* dict = dictionary.end - 19 * width - skew;
      for (uint64_t j = 0; j < 19; ++j) {
        const auto value = j * 0xff00000011ULL;
        std::memcpy(dict + j * width, &value, width);
      }
      for (unsigned n = 0; n <= 257; ++n) {
        auto* ids = reinterpret_cast<uint32_t*>(indices.end) - n;
        auto* result = output.end - n * width - skew;
        for (unsigned i = 0; i < n; ++i) ids[i] = (i * 7 + 18) % 19;
        parquet_scan::GatherAvx2(dict, ids, result, n, width);
        for (unsigned i = 0; i < n; ++i)
          CHECK(std::memcmp(result + i * width, dict + ids[i] * width, width) == 0);
      }
    }
  }
}
#endif

int main() {
  CheckLiteralSearch();
#if defined(QUIXOTE_TEST_SIMD_PARQUET)
  CheckPackedIndices();
#endif
#if defined(QUIXOTE_TEST_DICTIONARY_AVX2)
  CheckDictionaryGathers();
#endif
  CheckGroupHashes();
  CheckFilters<int32_t>();
  CheckFilters<int64_t>();
  CheckPairMasks<int32_t>();
  CheckPairMasks<int64_t>();
  CheckProducts();
}
