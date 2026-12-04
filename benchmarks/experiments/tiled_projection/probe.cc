// SPDX-License-Identifier: MIT
#include "tiled_projection.h"
#include "masked_projection.h"
#include "fused_kernel.h"
#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstring>
#include <ctime>
#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <vector>

uint64_t Number(std::string_view text, uint64_t maximum, bool zero = false) {
  uint64_t value = 0;
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
  if (error != std::errc{} || end != text.data() + text.size() || value > maximum || (!zero && !value))
    throw std::runtime_error("invalid probe size");
  return value;
}

int main(int argc, char** argv) try {
  using namespace quixote::detail;
  if (argc != 7) throw std::runtime_error("expected rows, iterations, clustered/scattered, alias/distinct, tile rows, window/count/direct/scratch");
  const auto rows = Number(argv[1], 1 << 26), iterations = Number(argv[2], 1 << 26);
  const std::string_view pattern(argv[3]), layout(argv[4]);
  const auto tile = Number(argv[5], 65536, true);
  const std::string_view policy(argv[6]);
  enum class Mode { Window, Count, Direct, Scratch };
  Mode mode;
  if (policy == "window") mode = Mode::Window;
  else if (policy == "count") mode = Mode::Count;
  else if (policy == "direct") mode = Mode::Direct;
  else if (policy == "scratch") mode = Mode::Scratch;
  else throw std::runtime_error("invalid materialization policy");
  if ((tile == 0) != (mode == Mode::Window)) throw std::runtime_error("invalid tile size for policy");
  if ((pattern != "clustered" && pattern != "scattered") || (layout != "alias" && layout != "distinct"))
    throw std::runtime_error("invalid probe mode");
  std::vector<int64_t> predicate(rows), left(layout == "distinct" ? rows : 0), right(rows);
  std::vector<uint64_t> expected;
  uint32_t sequence = 0;
  uint64_t sum = 0;
  for (uint64_t row = 0; row < rows; ++row) {
    sequence = sequence * 1664525U + 1013904223U;
    const auto value = static_cast<int64_t>((pattern == "clustered" ? row : sequence) % 1024);
    predicate[row] = value;
    right[row] = 2 * value + 1;
    if (!left.empty()) left[row] = 3 * value;
    if (value < 512) {
      const auto result = static_cast<uint64_t>(layout == "alias" ? value : 3 * value) + right[row];
      expected.push_back(result);
      sum += result;
    }
  }
  std::vector<uint64_t> output(expected.size());
  std::vector<uint64_t> scratch_output(mode == Mode::Scratch ? std::min(rows, uint64_t{65536}) : 0);
  const auto mask_rows = std::min(rows, tile ? tile : uint64_t{65536});
  std::vector<uint64_t> masks((mask_rows + 63) / 64);
  const auto* p = reinterpret_cast<const std::byte*>(predicate.data());
  const auto* a = left.empty() ? p : reinterpret_cast<const std::byte*>(left.data());
  const auto* b = reinterpret_cast<const std::byte*>(right.data());
  auto* destination = reinterpret_cast<std::byte*>(output.data());
  const auto project = [&] {
    uint64_t written = 0;
    for (uint64_t begin = 0; begin < rows;) {
      const auto count = std::min(uint64_t{65536}, rows - begin);
      const auto remaining = output.size() - written;
      auto* out = written ? destination + written * 8 : destination;
      uint64_t selected;
      if (mode == Mode::Window || mode == Mode::Count) {
        selected = mode == Mode::Count ? CountInt64(p + begin * 8, count, 512, true)
            : SelectInt64Masks(p + begin * 8, count, 512, true, masks.data());
        if (selected > remaining) throw std::runtime_error("output capacity exceeded");
        if (selected) {
          if (mode == Mode::Count) {
            if (AddTiledMasksInt64(p + begin * 8, a + begin * 8, b + begin * 8,
                count, 512, true, selected, tile, masks, out) != selected)
              throw std::runtime_error("count and mask population differ");
          } else AddMaskedInt64(a + begin * 8, b + begin * 8, count, masks.data(), selected, out);
        }
      } else {
        auto* temporary = reinterpret_cast<std::byte*>(scratch_output.data());
        selected = AddTiledMasksInt64(p + begin * 8, a + begin * 8, b + begin * 8,
            count, 512, true, mode == Mode::Scratch ? count : std::min(count, remaining),
            tile, masks, mode == Mode::Scratch ? temporary : out);
        if (selected > remaining) throw std::runtime_error("output capacity exceeded");
        if (mode == Mode::Scratch && selected) std::memcpy(out, temporary, selected * 8);
      }
      written += selected;
      begin += count;
    }
    return written;
  };
  const auto verify = [&] {
    if (output != expected) throw std::runtime_error("output oracle mismatch");
  };
  if (project() != expected.size()) throw std::runtime_error("count oracle mismatch");
  verify();
  const auto cpu_start = std::clock();
  const auto start = std::chrono::steady_clock::now();
  uint64_t observed = 0;
  for (uint64_t repeat = 0; repeat < iterations; ++repeat) observed += project();
  const auto wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  const auto cpu = double(std::clock() - cpu_start) / CLOCKS_PER_SEC;
  if (observed != expected.size() * iterations) throw std::runtime_error("timed count oracle mismatch");
  verify();
  std::cout << std::setprecision(12) << "{\"rows\":" << rows << ",\"iterations\":" << iterations
    << ",\"pattern\":\"" << pattern << "\",\"layout\":\"" << layout << "\",\"tile_rows\":" << tile
    << ",\"policy\":\"" << policy << "\",\"scratch_capacity_bytes\":" << scratch_output.capacity() * 8
    << ",\"window_rows\":65536,\"result_rows\":" << expected.size() << ",\"result_sum\":" << sum
    << ",\"observed_selected\":" << observed << ",\"mask_capacity_bytes\":" << masks.capacity() * 8
    << ",\"held_bytes\":0,\"cpu_threads\":1,\"validated\":true,\"long_elapsed_s\":" << wall
    << ",\"cpu_s\":" << cpu << "}\n";
} catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}
