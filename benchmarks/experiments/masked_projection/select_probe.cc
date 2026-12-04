// SPDX-License-Identifier: MIT
#include <bit>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace quixote::detail {
uint64_t SelectInt64MasksAvx2(const std::byte*, uint64_t, int64_t, bool, uint64_t*) noexcept;
}

uint64_t Positive(std::string_view argument, uint64_t maximum) {
  uint64_t value = 0;
  const auto [end, error] = std::from_chars(argument.data(), argument.data() + argument.size(), value);
  if (error != std::errc{} || end != argument.data() + argument.size() || value == 0 || value > maximum)
    throw std::runtime_error("invalid probe size");
  return value;
}

int main(int argc, char** argv) {
  try {
    if (argc != 5) throw std::runtime_error("expected rows, iterations, clustered/scattered, less/equal");
    const auto rows = Positive(argv[1], 1 << 26), iterations = Positive(argv[2], 1 << 26);
    const std::string_view pattern(argv[3]), operation(argv[4]);
    if ((pattern != "clustered" && pattern != "scattered") ||
        (operation != "less" && operation != "equal")) throw std::runtime_error("invalid probe mode");
    if (!__builtin_cpu_supports("avx2") || !__builtin_cpu_supports("popcnt"))
      throw std::runtime_error("probe requires native AVX2 and POPCNT");
    const bool less = operation == "less";
    std::vector<int64_t> input(rows);
    std::vector<uint64_t> wanted((rows + 63) / 64), masks(wanted.size());
    uint32_t sequence = 0;
    uint64_t expected = 0;
    for (uint64_t row = 0; row < rows; ++row) {
      sequence = sequence * 1664525U + 1013904223U;
      input[row] = static_cast<int64_t>((pattern == "clustered" ? row : sequence) % 1024) - 512;
      const bool keep = less ? input[row] < 0 : input[row] == 0;
      wanted[row / 64] |= uint64_t(keep) << (row % 64);
      expected += keep;
    }
    const auto select = [&] {
      return quixote::detail::SelectInt64MasksAvx2(
          reinterpret_cast<const std::byte*>(input.data()), rows, 0, less, masks.data());
    };
    if (select() != expected || masks != wanted) throw std::runtime_error("mask oracle mismatch");
    const auto cpu_start = std::clock();
    const auto start = std::chrono::steady_clock::now();
    uint64_t selected = 0;
    for (uint64_t repeat = 0; repeat < iterations; ++repeat) selected += select();
    const auto wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    const auto cpu = double(std::clock() - cpu_start) / CLOCKS_PER_SEC;
    if (selected != expected * iterations || masks != wanted)
      throw std::runtime_error("timed mask oracle mismatch");
    std::cout << std::setprecision(12) << "{\"rows\":" << rows << ",\"iterations\":" << iterations
      << ",\"pattern\":\"" << pattern << "\",\"operation\":\"" << operation
      << "\",\"result_sum\":" << selected << ",\"selected\":" << expected
      << ",\"held_bytes\":0,\"cpu_threads\":1,\"validated\":true,\"long_elapsed_s\":" << wall
      << ",\"cpu_s\":" << cpu << "}\n";
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
