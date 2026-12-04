// SPDX-License-Identifier: MIT
#include <chrono>
#include <cstdint>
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
#ifdef QUIXOTE_NATIVE_WAIT
#include <mach/mach_time.h>
#endif

using Clock = std::chrono::steady_clock;
constexpr std::size_t kSamples = 128;
struct Sample { double begin = 0, submitted = 0, completed = 0; };

int main(int argc, char** argv) {
  try {
    if (argc != 2 || (std::string_view(argv[1]) != "1" && std::string_view(argv[1]) != "128"))
      throw std::runtime_error("usage: arrival_probe 1|128");
    const std::size_t callers = std::string_view(argv[1]) == "1" ? 1 : 128;
#ifdef QUIXOTE_NATIVE_WAIT
    mach_timebase_info_data_t timebase{};
    if (mach_timebase_info(&timebase) != KERN_SUCCESS || !timebase.numer || !timebase.denom)
      throw std::runtime_error("mach_timebase_info failed");
    uint64_t native_start = 0;
    constexpr auto backend = "mach_wait_until";
#else
    constexpr auto backend = "sleep_until";
#endif
    std::vector<Sample> samples(kSamples);
    std::latch ready(callers), go(1);
    Clock::time_point start;
    auto elapsed = [&] { return std::chrono::duration<double>(Clock::now() - start).count(); };
    auto observe = [&](std::size_t index) {
      auto& sample = samples[index];
      const auto ns = uint64_t(10000 + index * 1000) * 1000;
      const auto deadline = start + std::chrono::nanoseconds(ns);
      sample.begin = elapsed();
#ifdef QUIXOTE_NATIVE_WAIT
      const auto ticks = native_start + (ns * timebase.denom + timebase.numer - 1) / timebase.numer;
      do {
        if (mach_wait_until(ticks) != KERN_SUCCESS) throw std::runtime_error("mach_wait_until failed");
      } while (Clock::now() < deadline);
#else
      std::this_thread::sleep_until(deadline);
#endif
      sample.submitted = elapsed();
      // A second clock read only: no query construction or execution occurs.
      sample.completed = elapsed();
    };
    std::mutex error_mutex;
    std::exception_ptr error;
    bool aborted = false;
    std::vector<std::jthread> threads;
    threads.reserve(callers);
    const auto cpu_start = std::clock();
    try {
      for (std::size_t worker = 0; worker < callers; ++worker) {
        threads.emplace_back([&, worker] {
          ready.count_down();
          go.wait();
          if (aborted) return;
          try {
            for (auto index = worker; index < kSamples; index += callers) observe(index);
          } catch (...) {
            std::lock_guard lock(error_mutex);
            if (!error) error = std::current_exception();
          }
        });
      }
    } catch (...) {
      aborted = true;
      go.count_down();
      throw;
    }
    ready.wait();
    start = Clock::now();
#ifdef QUIXOTE_NATIVE_WAIT
    native_start = mach_absolute_time();
#endif
    go.count_down();
    for (auto& thread : threads) thread.join();
    if (error) std::rethrow_exception(error);
    const auto wall = elapsed();
    const auto cpu = double(std::clock() - cpu_start) / CLOCKS_PER_SEC;
    std::cout << std::setprecision(17)
      << "{\"engine\":\"arrival-clock\",\"wait_backend\":\"" << backend
      << "\",\"callers\":" << callers << ",\"cpu_includes_thread_creation\":true"
      << ",\"long_elapsed_s\":" << wall << ",\"cpu_s\":" << cpu
      << ",\"held_bytes\":0,\"short_samples\":[";
    for (std::size_t i = 0; i < samples.size(); ++i) {
      const auto& sample = samples[i];
      if (i) std::cout << ',';
      std::cout << "{\"scheduled_us\":" << 10000 + i * 1000
        << ",\"sleep_begin_s\":" << sample.begin << ",\"submitted_s\":" << sample.submitted
        << ",\"completed_s\":" << sample.completed << ",\"during_long\":false}";
    }
    std::cout << "]}\n";
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
