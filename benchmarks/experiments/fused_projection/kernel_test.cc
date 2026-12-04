// SPDX-License-Identifier: MIT
#include "fused_kernel.h"
#include "array_fixture.h"
#include <array>
#include <cstring>
#include <iostream>
#include <sys/mman.h>
#include <unistd.h>

using quixote::detail::FilterAddInt64;
using quixote::detail::CountInt64;

namespace {
class Guarded {
 public:
  explicit Guarded(std::size_t bytes) {
    const auto page = static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
    const auto writable = ((bytes + page - 1) / page + 1) * page;
    extent_ = writable + page;
    base_ = mmap(nullptr, extent_, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    CHECK(base_ != MAP_FAILED);
    auto* end = static_cast<std::byte*>(base_) + writable;
    CHECK(mprotect(end, page, PROT_NONE) == 0);
    data = end - bytes;
  }
  ~Guarded() { munmap(base_, extent_); }
  std::byte* data;
 private:
  void* base_;
  std::size_t extent_;
};

class KernelCase {
 public:
  KernelCase(uint64_t count, bool misaligned)
      : rows(count), unaligned(misaligned), predicate(count * 8 + misaligned),
        left(count * 8 + misaligned), right(count * 8 + misaligned),
        output(count * 8 + misaligned) {}
  void Check(uint16_t pattern, bool less, unsigned alias, int64_t literal) {
    const auto bytes = rows * 8;
    const std::array<int64_t, 4> xs{INT64_MAX, INT64_MIN, -7, 13}, ys{1, -1, 21, -34};
    for (uint64_t row = 0; row < rows; ++row) {
      const int64_t p = pattern & (1U << (row % 16)) ? INT64_MIN : INT64_MAX;
      std::memcpy(predicate.data + row * 8, &p, 8);
      std::memcpy(left.data + row * 8, &xs[row % 4], 8);
      std::memcpy(right.data + row * 8, &ys[row % 4], 8);
    }
    auto* p = (alias == 1 || alias == 4) ? left.data : alias == 2 ? right.data : predicate.data;
    auto* r = alias >= 3 ? left.data : right.data;
    std::vector<uint64_t> expected;
    for (uint64_t row = 0; row < rows; ++row) {
      int64_t value;
      uint64_t a, b;
      std::memcpy(&value, p + row * 8, 8);
      std::memcpy(&a, left.data + row * 8, 8);
      std::memcpy(&b, r + row * 8, 8);
      if (less ? value < literal : value == literal) expected.push_back(a + b);
    }
    if (unaligned) output.data[bytes] = std::byte{0x5a};
    CHECK(CountInt64(p, rows, literal, less) == expected.size());
    auto* destination = output.data + bytes - expected.size() * 8;
    const auto selected = FilterAddInt64(p, left.data, r, rows, literal, less,
        expected.size(), destination);
    CHECK(selected == expected.size());
    if (selected) CHECK(std::memcmp(destination, expected.data(), selected * 8) == 0);
    if (unaligned) CHECK(output.data[bytes] == std::byte{0x5a});
  }
 private:
  uint64_t rows;
  bool unaligned;
  Guarded predicate, left, right, output;
};
}

int main() try {
  CHECK(CountInt64(nullptr, 0, 0, true) == 0);
  CHECK(FilterAddInt64(nullptr, nullptr, nullptr, 0, 0, true, 0, nullptr) == 0);
  for (uint64_t rows = 1; rows <= 129; ++rows) {
    for (bool unaligned : {false, true}) {
      KernelCase test(rows, unaligned);
      for (unsigned alias = 0; alias < 5; ++alias)
        for (bool less : {false, true}) test.Check(0xa55a, less, alias, less ? 0 : INT64_MIN);
    }
  }
  for (uint64_t rows : {509, 32768, 65536}) {
    KernelCase test(rows, true);
    for (uint16_t pattern : {0, 0xffff, 0x0001, 0xa55a})
      for (unsigned alias = 0; alias < 5; ++alias)
        for (bool less : {false, true}) test.Check(pattern, less, alias, less ? 0 : INT64_MIN);
  }
  KernelCase sixteen(16, false);
  for (uint64_t pattern = 0; pattern < 65536; ++pattern)
    for (bool less : {false, true}) sixteen.Check(pattern, less, 0, less ? 0 : INT64_MIN);
  for (int64_t literal : {INT64_MIN, INT64_MAX, int64_t{0}, int64_t{-7}, int64_t{13}})
    for (unsigned alias = 0; alias < 5; ++alias)
      for (bool less : {false, true}) sixteen.Check(0xa55a, less, alias, literal);
} catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}
