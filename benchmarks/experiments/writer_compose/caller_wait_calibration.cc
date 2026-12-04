// SPDX-License-Identifier: MIT
#include "caller_wait.h"
#include "check.h"
#include <array>
#include <chrono>
#include <exception>
#include <iostream>
#include <latch>
#include <optional>
#include <thread>
#include <vector>

namespace cw = quixote::benchmarks::caller_wait;
using Clock = std::chrono::steady_clock;
struct Sample { uint64_t wall, cpu, queue, running, slices, tid; };
std::vector<Sample> Run(unsigned count, bool sleep) {
  std::vector<Sample> samples(count);
  std::vector<std::exception_ptr> errors(count);
  std::latch ready(count), go(1);
  std::vector<std::jthread> threads;
  for (unsigned i = 0; i < count; ++i) threads.emplace_back([&, i] {
    std::optional<cw::Reader> reader;
    try { reader.emplace(); } catch (...) { errors[i] = std::current_exception(); }
    ready.count_down(); go.wait();
    if (errors[i]) return;
    try {
      const auto wall = Clock::now();
      const auto before = reader->Read();
      const auto cpu = cw::ThreadCPU();
      if (sleep) std::this_thread::sleep_for(std::chrono::milliseconds(200));
      else while (cw::ThreadCPU() - cpu < 200000000) {}
      const auto cpu_end = cw::ThreadCPU();
      const auto after = reader->Read();
      CHECK(after.queue >= before.queue && after.running >= before.running && after.slices >= before.slices);
      samples[i] = {uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - wall).count()),
          cpu_end - cpu, after.queue - before.queue, after.running - before.running,
          after.slices - before.slices, reader->tid()};
    } catch (...) { errors[i] = std::current_exception(); }
  });
  ready.wait(); go.count_down();
  for (auto& thread : threads) thread.join();
  for (const auto& error : errors) if (error) std::rethrow_exception(error);
  return samples;
}
int main() {
  try {
    const auto parsed = cw::Parse("123 456 7\n");
    CHECK(parsed.running == 123 && parsed.queue == 456 && parsed.slices == 7);
    for (auto invalid : {"1 2", "1 x 3", "1 -2 3", "1 2 3 4"}) {
      bool rejected = false;
      try { cw::Parse(invalid); } catch (const std::runtime_error&) { rejected = true; }
      CHECK(rejected);
    }
    const auto alone = Run(1, false), shared = Run(2, false), sleeping = Run(1, true);
    CHECK(alone[0].cpu >= 200000000 && alone[0].running > 0);
    CHECK(shared[0].cpu >= 200000000 && shared[1].cpu >= 200000000);
    CHECK(shared[0].queue + shared[1].queue > 50000000);
    CHECK(shared[0].tid != shared[1].tid);
    CHECK(sleeping[0].cpu < 30000000 && sleeping[0].wall - sleeping[0].cpu > 150000000);
    std::cout << "{\"calibrated\":1,\"samples\":[";
    bool comma = false;
    for (const auto& [name, samples] : std::array<std::pair<const char*, std::vector<Sample>>, 3>{{
        {"alone", alone}, {"shared", shared}, {"sleep", sleeping}}}) {
      for (const auto& s : samples) {
        if (comma) std::cout << ','; comma = true;
        std::cout << "{\"case\":\"" << name << "\",\"wall_ns\":" << s.wall << ",\"cpu_ns\":" << s.cpu
                  << ",\"runqueue_ns\":" << s.queue << ",\"running_ns\":" << s.running
                  << ",\"slices\":" << s.slices << ",\"tid\":" << s.tid << '}';
      }
    }
    std::cout << "]}\n";
  } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
