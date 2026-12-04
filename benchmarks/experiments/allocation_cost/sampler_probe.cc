// SPDX-License-Identifier: MIT
#include <gperftools/profiler.h>
#include <atomic>
#include <array>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <latch>
#include <pthread.h>
#include <thread>
#include <time.h>

namespace {
// Set before profiling; this Linux executable reads the role through static TLS.
thread_local unsigned role = 0;
constexpr unsigned kBusy = 5, kSleep = 3;
std::atomic<uint64_t> samples[1 + kBusy + kSleep]{};
static_assert(std::atomic<uint64_t>::is_always_lock_free);

uint64_t ThreadCPU() {
  timespec value{};
  if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &value)) std::terminate();
  return uint64_t(value.tv_sec) * 1000000000 + value.tv_nsec;
}

int CountSample(void*) {
  samples[role].fetch_add(1, std::memory_order_relaxed);
  return 1;
}

void* ReturnArgument(void* argument) { return argument; }

[[gnu::noinline]] uint64_t Busy() {
  const auto begin = ThreadCPU();
  uint64_t value = 1;
  do {
    for (unsigned i = 0; i < 100000; ++i) value = value * 2862933555777941757ULL + 3037000493;
  } while (ThreadCPU() - begin < 500000000);
  return value;
}
}  // namespace

int main(int argc, char** argv) {
  if (argc != 2) return 2;
  int argument = 7;
  void* returned = nullptr;
  pthread_t forwarding;
  if (pthread_create(&forwarding, nullptr, ReturnArgument, &argument) ||
      pthread_join(forwarding, &returned) || returned != &argument) {
    std::cerr << "thread argument/return mismatch\n";
    return 2;
  }
  std::latch ready(kBusy + kSleep), go(1);
  std::array<uint64_t, kBusy + kSleep> cpu{}, values{};
  std::array<std::thread, kBusy + kSleep> workers;
  for (unsigned i = 0; i < workers.size(); ++i) workers[i] = std::thread([&, i] {
    role = i + 1; ready.count_down(); go.wait();
    const auto begin = ThreadCPU();
    if (i < kBusy) values[i] = Busy();
    else std::this_thread::sleep_for(std::chrono::milliseconds(750));
    cpu[i] = ThreadCPU() - begin;
  });
  ready.wait();
  ProfilerOptions options{};
  options.filter_in_thread = CountSample;
  const bool started = ProfilerStartWithOptions(argv[1], &options);
  const auto main_begin = ThreadCPU();
  go.count_down();
  for (auto& worker : workers) worker.join();
  const auto main_cpu = ThreadCPU() - main_begin;
  if (started) ProfilerStop();
  const auto main_samples = samples[0].load();
  uint64_t busy_cpu = 0, sleep_cpu = 0, busy_samples = 0, sleep_samples = 0;
  for (unsigned i = 0; i < workers.size(); ++i) {
    if (i < kBusy) { busy_cpu += cpu[i]; busy_samples += samples[i + 1].load(); }
    else { sleep_cpu += cpu[i]; sleep_samples += samples[i + 1].load(); }
  }
  const auto total = main_samples + busy_samples + sleep_samples;
  std::cout << "{\"started\":" << started << ",\"busy_cpu_ns\":" << busy_cpu
    << ",\"sleep_cpu_ns\":" << sleep_cpu << ",\"main_cpu_ns\":" << main_cpu
    << ",\"busy_samples\":" << busy_samples << ",\"sleep_samples\":" << sleep_samples
    << ",\"main_samples\":" << main_samples << ",\"busy_sample_counts\":[";
  bool balanced = true;
  for (unsigned i = 0; i < kBusy; ++i) {
    const auto count = samples[i + 1].load();
    std::cout << (i ? "," : "") << count;
    balanced &= count * kBusy * 2 >= busy_samples && count * kBusy * 2 <= busy_samples * 3;
  }
  std::cout << "],\"busy_cpu_counts_ns\":[";
  for (unsigned i = 0; i < kBusy; ++i) {
    std::cout << (i ? "," : "") << cpu[i];
    balanced &= cpu[i] >= 500000000;
  }
  uint64_t value = 0;
  for (auto result : values) value ^= result;
  std::cout << "],\"value\":" << value << "}\n";
  if (!started || busy_cpu < kBusy * 500000000ULL || sleep_cpu > 25000000 || main_cpu > 25000000 ||
      total < kBusy * 25 || busy_samples * 4 < total * 3 || !balanced) {
    std::cerr << "sampler did not attribute CPU across busy workers\n";
    return 1;
  }
}
