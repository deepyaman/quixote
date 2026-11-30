// SPDX-License-Identifier: Apache-2.0
#include "runtime_filter.h"
#include "check.h"
#include <array>
#include <bit>
#include <cstring>
#include <limits>

using namespace quixote::detail;

int main() {
  auto* resource = std::pmr::new_delete_resource();
  for (bool wide : {false, true}) {
    const int64_t lo = wide ? INT64_MIN : -511, hi = wide ? INT64_MAX : 777;
    RuntimeFilter filter(lo, hi, 53, 256, resource);
    CHECK(filter.dense() != wide);
    filter.Insert(lo);
    filter.Insert(hi);
    for (int i = -255; i <= 255; i += 10) filter.Insert(i);
    CHECK(filter.words().size_bytes() <= 256);
    if (wide) {
      size_t false_positives = 0;
      for (int i = 1000; i < 11000; ++i) false_positives += filter.Contains(i);
      CHECK(false_positives < 2000);
    }
    for (unsigned width : {4u, 8u}) {
      std::array<std::byte, 513> bytes;
      for (unsigned trial = 0; trial < 20; ++trial) {
        uint64_t expected = 0;
        for (unsigned i = 0; i < 64; ++i) {
          int64_t key = -300 + 31 * int64_t(trial) + i;
          if (width == 8 && i == 0) key = lo;
          if (width == 8 && i == 1) key = hi;
          auto narrow = static_cast<int32_t>(key);
          if (width == 4) std::memcpy(bytes.data() + 1 + i * width, &narrow, width);
          else std::memcpy(bytes.data() + 1 + i * width, &key, width);
          bool member = key == lo || key == hi || (key >= -255 && key <= 255 && (key + 255) % 10 == 0);
          CHECK(!member || filter.Contains(key));
          if (!wide) CHECK(filter.Contains(key) == member);
          if (filter.Contains(key)) expected |= uint64_t{1} << i;
        }
        for (unsigned n = 1; n <= 64; ++n) {
          const auto tail = UINT64_MAX >> (64 - n);
          CHECK(filter.Mask(bytes.data() + 1, width, n) == (expected & tail));
        }
      }
    }
  }
  // Keys differing by the padded bitmap domain or by 2^32 must not alias.
  for (int64_t low : {INT64_MIN, int64_t{-73}, INT64_MAX - 511}) {
    RuntimeFilter filter(low, low + 511, 13, 64, resource);
    filter.Insert(low);
    filter.Insert(low + 255);
    filter.Insert(low + 511);
    const std::array<uint64_t, 8> delta{0, 511, 255, 256, 512, 0x100000000, UINT64_MAX, 510};
    std::array<int64_t, 64> keys;
    for (size_t i = 0; i < keys.size(); ++i)
      keys[i] = std::bit_cast<int64_t>(uint64_t(low) + delta[i % 8]);
    for (unsigned n = 1; n <= 64; ++n)
      CHECK(filter.Mask(std::as_bytes(std::span(keys)).data(), 8, n) ==
            (UINT64_C(0x0707070707070707) & (UINT64_MAX >> (64 - n))));
  }
  RuntimeFilter empty(INT64_MAX, INT64_MIN, 0, 0, resource);
  CHECK(empty.empty() && !empty.Contains(0));
}
