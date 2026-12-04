// SPDX-License-Identifier: MIT
#include "tiled_projection.h"
#include "fused_kernel.h"
#include "check.h"
#include "quixote/error.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <iostream>
#include <vector>
#include <sys/mman.h>
#include <unistd.h>

using namespace quixote;
using namespace quixote::detail;

namespace {
class Guarded {
 public:
  explicit Guarded(std::size_t bytes) {
    const auto page = static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
    const auto writable = (bytes + page - 1) / page * page;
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

void LiteralOutput() {
  const std::array<int64_t, 4> p{-1, 1, -2, 2}, a{INT64_MAX, 3, 5, 8}, b{1, 11, -6, -9};
  const std::array<uint64_t, 2> expected{uint64_t{1} << 63, UINT64_MAX};
  std::array<uint64_t, 1> masks{};
  Guarded output(16);
  const auto* predicate = reinterpret_cast<const std::byte*>(p.data());
  CHECK(CountInt64(predicate, 4, 0, true) == 2);
  const auto written = AddTiledMasksInt64(predicate,
      reinterpret_cast<const std::byte*>(a.data()), reinterpret_cast<const std::byte*>(b.data()),
      4, 0, true, 2, 3, masks, output.data);
  CHECK(written == 2);
  CHECK(std::memcmp(output.data, expected.data(), 16) == 0);
}

void SpareCapacity() {
  const std::array<int64_t, 4> p{-1, 1, -2, 2}, a{INT64_MAX, 3, 5, 8}, b{1, 11, -6, -9};
  const std::array<uint64_t, 2> expected{uint64_t{1} << 63, UINT64_MAX};
  std::array<uint64_t, 1> masks{};
  Guarded output(24);
  const auto written = AddTiledMasksInt64(reinterpret_cast<const std::byte*>(p.data()),
      reinterpret_cast<const std::byte*>(a.data()), reinterpret_cast<const std::byte*>(b.data()),
      4, 0, true, 3, 3, masks, output.data);
  CHECK(written == 2);
  CHECK(std::memcmp(output.data, expected.data(), 16) == 0);
}

void Boundaries(uint64_t rows, uint16_t pattern, uint64_t tile, bool unaligned, unsigned alias, bool less) {
  Guarded p(rows * 8 + unaligned), a(rows * 8 + unaligned), b(rows * 8 + unaligned);
  auto* predicate = p.data;
  auto* left = a.data;
  auto* right = b.data;
  const std::array<int64_t, 4> lhs{INT64_MAX, INT64_MIN, -7, 13}, rhs{1, -1, 21, -34};
  for (uint64_t row = 0; row < rows; ++row) {
    const int64_t value = pattern & (1U << (row % 16)) ? INT64_MIN : INT64_MAX;
    std::memcpy(predicate + row * 8, &value, 8);
    std::memcpy(left + row * 8, &lhs[row % 4], 8);
    std::memcpy(right + row * 8, &rhs[row % 4], 8);
  }
  if (alias == 1) predicate = left;
  if (alias == 2) right = left;
  if (alias == 3) predicate = right = left;
  if (alias == 4) predicate = right;
  const int64_t literal = less ? 0 : INT64_MIN;
  std::vector<uint64_t> expected;
  for (uint64_t row = 0; row < rows; ++row) {
    int64_t value;
    uint64_t x, y;
    std::memcpy(&value, predicate + row * 8, 8);
    std::memcpy(&x, left + row * 8, 8);
    std::memcpy(&y, right + row * 8, 8);
    if (less ? value < literal : value == literal) expected.push_back(x + y);
  }
  CHECK(CountInt64(predicate, rows, literal, less) == expected.size());
  const auto words = (std::min(rows, tile) + 63) / 64;
  Guarded scratch(words * 8), output(expected.size() * 8 + unaligned);
  if (unaligned) output.data[expected.size() * 8] = std::byte{0x5a};
  const auto written = AddTiledMasksInt64(predicate, left, right, rows, literal, less,
      expected.size(), tile, {reinterpret_cast<uint64_t*>(scratch.data), words}, output.data);
  CHECK(written == expected.size());
  if (written) CHECK(std::memcmp(output.data, expected.data(), written * 8) == 0);
  if (unaligned) CHECK(output.data[expected.size() * 8] == std::byte{0x5a});
}

void InvalidCapacityAndScratch() {
  const std::array<int64_t, 4> p{-1, 1, -2, 2}, values{1, 2, 3, 4};
  const auto* predicate = reinterpret_cast<const std::byte*>(p.data());
  const auto* input = reinterpret_cast<const std::byte*>(values.data());
  std::array<uint64_t, 1> scratch{};
  for (uint64_t selected : {uint64_t{0}, uint64_t{1}}) {
    Guarded output(selected * 8);
    bool failed = false;
    try { AddTiledMasksInt64(predicate, input, input, 4, 0, true, selected, 3, scratch, output.data); }
    catch (const EngineError& error) { failed = error.code() == ErrorCode::Internal; }
    CHECK(failed);
  }
  for (uint64_t tile : {uint64_t{0}, uint64_t{3}, uint64_t{65537}}) {
    Guarded output(16);
    bool failed = false;
    try {
      AddTiledMasksInt64(predicate, input, input, 4, 0, true, 2,
          tile, tile == 3 ? std::span<uint64_t>{} : std::span<uint64_t>(scratch), output.data);
    } catch (const EngineError& error) { failed = error.code() == ErrorCode::Invalid; }
    CHECK(failed);
  }
}
}

int main() try {
  LiteralOutput();
  SpareCapacity();
  for (uint64_t rows = 0; rows <= 129; ++rows)
    for (bool unaligned : {false, true})
      for (unsigned alias = 0; alias < 5; ++alias)
        for (bool less : {false, true})
          Boundaries(rows, 0xa55a, 17, unaligned, alias, less);
  for (uint64_t rows : {4095, 4096, 4097, 65535, 65536, 65537})
    for (uint64_t tile : {64, 4096, 16384})
      for (uint16_t pattern : {0x0000, 0xffff, 0xa55a, 0x8001})
        for (bool less : {false, true}) Boundaries(rows, pattern, tile, true, 0, less);
  InvalidCapacityAndScratch();
} catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}
