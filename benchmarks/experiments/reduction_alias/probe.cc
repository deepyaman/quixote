// SPDX-License-Identifier: MIT
#include "benchmarks/experiments/masked_reduce/masked_reduce.h"
#include "kernels.h"
#include "check.h"
#include <array>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <iomanip>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

int main(int argc, char** argv) {
  CHECK(argc == 4);
  const std::string_view layout(argv[3]);
  CHECK(layout == "left" || layout == "right" || layout == "separate");
  const uint64_t iterations = std::stoull(argv[1]);
  CHECK(iterations && iterations <= 1000000);
  constexpr uint64_t rows = 32768;
  struct Case { const char* name; uint64_t sum, count; int64_t limit; };
  constexpr std::array cases{
      Case{"all", 1627488256, 32768, INT64_MAX},
      Case{"none", 0, 0, 0},
      Case{"clustered", 796966912, 16384, 512},
      Case{"alternating", 805339136, 16384, 1},
      Case{"sparse", 25119232, 512, 1},
      Case{"random", 805767576, 16392, 1}};
  std::vector<int64_t> predicate(rows), right(rows);
  bool found = false;
  for (const auto& test : cases) {
    if (test.name != std::string_view(argv[2])) continue;
    found = true;
    for (uint32_t row = 0; row < rows; ++row) {
      auto p = int64_t(row % 1024);
      if (test.name == std::string_view("alternating")) p = row & 1;
      if (test.name == std::string_view("sparse")) p = row % 64 != 0;
      if (test.name == std::string_view("random")) p = ((row * uint32_t{0x9e3779b1}) >> 24) & 1;
      predicate[row] = p;
      right[row] = 3 * int64_t(row) + 5;
    }
    const auto* p = reinterpret_cast<const std::byte*>(predicate.data());
    const auto* r = reinterpret_cast<const std::byte*>(right.data());
    const auto separate = predicate;
    const auto* a = layout == "separate" ? reinterpret_cast<const std::byte*>(separate.data()) : p;
    const auto* b = r;
    if (layout == "right") std::swap(a, b);
    const auto one = quixote::detail::FilterSumInt64(p, a, b, rows, test.limit, true);
    CHECK(one.sum == test.sum && one.count == test.count);
    uint64_t checksum = 0;
    const auto cpu_start = std::clock();
    const auto start = std::chrono::steady_clock::now();
    for (uint64_t i = 0; i < iterations; ++i) {
      const auto result = quixote::detail::FilterSumInt64(p, a, b, rows, test.limit, true);
      checksum += result.sum + result.count;
    }
    const auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    const auto cpu = double(std::clock() - cpu_start) / CLOCKS_PER_SEC;
    CHECK(checksum == iterations * (test.sum + test.count));
    std::cout << std::setprecision(12) << "{\"pattern\":\"" << test.name
              << "\",\"layout\":\"" << layout
              << "\",\"rows\":" << rows << ",\"iterations\":" << iterations
              << ",\"sum\":" << one.sum << ",\"count\":" << one.count
              << ",\"validated\":true,\"held_bytes\":0,\"cpu_threads\":1,\"long_elapsed_s\":" << elapsed
              << ",\"cpu_s\":" << cpu << '}';
  }
  CHECK(found);
  std::cout << '\n';
}
