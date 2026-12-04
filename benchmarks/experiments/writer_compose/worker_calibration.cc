// SPDX-License-Identifier: MIT
#include "caller_wait.h"
#include "tbb/executor.h"
#include <oneapi/tbb/global_control.h>
#include <oneapi/tbb/info.h>
#include <algorithm>
#include <atomic>
#include <exception>
#include <iostream>
#include <mutex>
#include <numeric>
#include <set>
#include <vector>

namespace cw = quixote::benchmarks::caller_wait;
int main(int argc, char** argv) {
  try {
    if (argc != 2) throw std::runtime_error("expected WORKERS");
    const auto workers = std::stoull(argv[1]);
    if (!workers || workers > 64) throw std::runtime_error("invalid worker count");
    std::vector<uint64_t> tids(workers), cpu(workers);
    std::atomic<unsigned> active{0}, peak{0};
    std::mutex mutex;
    std::exception_ptr error;
    // Drain accepted captures before their referenced state unwinds on a failed submit.
    auto executor = quixote::detail::MakeTbbExecutor(workers);
    for (size_t i = 0; i < workers; ++i) {
      if (!executor->Submit([&, i] {
        const auto count = ++active;
        auto old = peak.load();
        while (old < count && !peak.compare_exchange_weak(old, count)) {}
        try {
          tids[i] = quixote::detail::NativeThreadID();
          const auto start = cw::ThreadCPU();
          while (cw::ThreadCPU() - start < 200000000) {}
          cpu[i] = cw::ThreadCPU() - start;
        } catch (...) {
          std::lock_guard lock(mutex);
          if (!error) error = std::current_exception();
        }
        --active;
      })) throw std::runtime_error("executor rejected within declared capacity");
    }
    executor->Drain(); executor->Close();
    if (error) std::rethrow_exception(error);
    if (active || std::ranges::any_of(cpu, [](auto ns) { return ns < 200000000; }))
      throw std::runtime_error("incomplete worker CPU calibration");
    const std::set<uint64_t> unique(tids.begin(), tids.end());
    if (unique.contains(0) || peak > workers || executor->capacity() != workers)
      throw std::runtime_error("invalid worker calibration identity or capacity");
    std::cout << "{\"complete\":1,\"arena_capacity\":" << workers
              << ",\"default_concurrency\":" << oneapi::tbb::info::default_concurrency()
              << ",\"global_limit\":" << oneapi::tbb::global_control::active_value(
                    oneapi::tbb::global_control::max_allowed_parallelism)
              << ",\"observed_peak\":" << peak << ",\"distinct_workers\":" << unique.size()
              << ",\"cpu_ns\":" << std::accumulate(cpu.begin(), cpu.end(), uint64_t{0}) << "}\n";
  } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
