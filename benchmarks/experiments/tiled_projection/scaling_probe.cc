// SPDX-License-Identifier: MIT
#include "masked_projection.h"
#include "fused_kernel.h"
#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstring>
#include <ctime>
#include <exception>
#include <iomanip>
#include <iostream>
#include <latch>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <vector>

uint64_t Size(std::string_view argument, uint64_t maximum) {
  uint64_t value = 0;
  const auto [end, error] = std::from_chars(argument.data(), argument.data() + argument.size(), value);
  if (error != std::errc{} || end != argument.data() + argument.size() || !value || value > maximum)
    throw std::runtime_error("invalid probe size");
  return value;
}

struct Window {
  uint64_t begin, rows, offset, selected;
};

int main(int argc, char** argv) try {
  using namespace quixote::detail;
  if (argc != 6) throw std::runtime_error("expected rows, iterations, workers, clients, window/fused");
  const auto rows = Size(argv[1], 1 << 24), iterations = Size(argv[2], 1 << 20);
  const auto workers = Size(argv[3], 64), clients = Size(argv[4], 16);
  const std::string_view mode(argv[5]);
  if (mode != "window" && mode != "fused") throw std::runtime_error("invalid projection mode");
  if (iterations % clients) throw std::runtime_error("iterations must be divisible by clients");
  if (rows * (clients + 3) * 8 > 512ULL << 20) throw std::runtime_error("probe storage exceeds 512 MiB");
  std::vector<int64_t> left(rows), right(rows);
  std::vector<uint64_t> expected;
  std::vector<Window> windows;
  uint64_t sum = 0, max_window = 0, begin = 0;
  // Eight fixed context ranges keep small inputs parallel too.
  for (uint64_t context = 0; context < 8; ++context) {
    const auto end = begin + rows / 8 + (context < rows % 8);
    while (begin < end) {
      const auto count = std::min<uint64_t>(65536, end - begin);
      const auto offset = expected.size();
      for (uint64_t row = begin; row < begin + count; ++row) {
        left[row] = row % 1024;
        right[row] = 2 * left[row] + 1;
        if (left[row] < 512) { expected.push_back(left[row] + right[row]); sum += expected.back(); }
      }
      windows.push_back({begin, count, offset, expected.size() - offset});
      max_window = std::max(max_window, count);
      begin += count;
    }
  }
  // Each client owns its output; all clients read the same immutable input.
  std::vector<std::vector<uint64_t>> outputs(clients, std::vector<uint64_t>(expected.size()));
  std::vector<std::vector<uint64_t>> masks(workers,
      std::vector<uint64_t>((max_window + 63) / 64));
  std::vector<uint64_t> observed(workers);
  const auto* a = reinterpret_cast<const std::byte*>(left.data());
  const auto* b = reinterpret_cast<const std::byte*>(right.data());
  const auto project = [&](uint64_t worker) {
    uint64_t selected = 0;
    for (uint64_t task = worker; task < windows.size() * clients; task += workers) {
      const auto client = task / windows.size();
      const auto& window = windows[task % windows.size()];
      auto* out = reinterpret_cast<std::byte*>(outputs[client].data() + window.offset);
      const auto* x = a + window.begin * 8;
      const auto* y = b + window.begin * 8;
      uint64_t count;
      if (mode == "window") {
        count = SelectInt64Masks(x, window.rows, 512, true, masks[worker].data());
        if (count > window.selected) throw std::runtime_error("output capacity exceeded");
        if (count) AddMaskedInt64(x, y, window.rows, masks[worker].data(), count, out);
      } else {
        count = FilterAddInt64(x, x, y, window.rows, 512, true, window.selected, out);
      }
      selected += count;
    }
    return selected;
  };
  std::latch ready(workers), start(1);
  bool abandoned = false;  // Published to workers by the start latch.
  std::mutex error_mutex;
  std::exception_ptr first_error;
  const auto failed = [&] {
    std::lock_guard lock(error_mutex);
    if (!first_error) first_error = std::current_exception();
  };
  std::vector<std::jthread> threads;
  threads.reserve(workers);
  try {
    for (uint64_t worker = 0; worker < workers; ++worker) threads.emplace_back([&, worker] {
      try { observed[worker] = project(worker); }
      catch (...) { failed(); }
      ready.count_down();
      start.wait();
      if (abandoned) return;
      try {
        uint64_t selected = 0;
        for (uint64_t repeat = 0; repeat < iterations / clients; ++repeat)
          selected += project(worker);
        observed[worker] = selected;
      } catch (...) { failed(); }
    });
  } catch (...) {
    abandoned = true;
    start.count_down();
    throw;
  }
  ready.wait();
  // No worker writes again until start. Validate every warm output outside timing.
  bool warm_valid = true;
  uint64_t warm_selected = 0;
  for (auto value : observed) warm_selected += value;
  for (const auto& output : outputs) warm_valid &= output == expected;
  warm_valid &= warm_selected == expected.size() * clients;
  abandoned = !warm_valid || bool(first_error);
  const auto cpu_begin = std::clock();
  const auto wall_begin = std::chrono::steady_clock::now();
  start.count_down();
  threads.clear();
  const auto wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - wall_begin).count();
  const auto cpu = double(std::clock() - cpu_begin) / CLOCKS_PER_SEC;
  if (first_error) std::rethrow_exception(first_error);
  if (!warm_valid) throw std::runtime_error("warm output/count oracle mismatch");
  uint64_t total = 0;
  for (auto value : observed) total += value;
  if (total != expected.size() * iterations) throw std::runtime_error("timed count oracle mismatch");
  for (const auto& output : outputs)
    if (output != expected) throw std::runtime_error("timed output oracle mismatch");
  std::cout << std::setprecision(12) << "{\"scope\":\"preallocated-kernels\",\"mode\":\"" << mode
    << "\",\"rows\":" << rows << ",\"iterations\":" << iterations << ",\"clients\":" << clients
    << ",\"cpu_threads\":" << workers << ",\"contexts\":8,\"max_window_rows\":" << max_window
    << ",\"result_rows\":" << expected.size()
    << ",\"result_sum\":" << sum << ",\"observed_selected\":" << total
    << ",\"held_bytes\":0,\"validated\":true,\"long_elapsed_s\":" << wall
    << ",\"cpu_s\":" << cpu << "}\n";
} catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}
