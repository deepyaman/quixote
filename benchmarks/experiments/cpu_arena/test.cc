// SPDX-License-Identifier: MIT
#include <atomic>
#include <chrono>
#include <latch>
#include <semaphore>
#include <thread>

#include "check.h"
#include "tbb/executor.h"

using namespace quixote::detail;
using namespace std::chrono_literals;

int main() {
  auto pool = MakeTbbExecutor({4, 1});
  CHECK(pool->capacity() == 4);
  std::latch entered(1), release(1);
  std::binary_semaphore second{0}, read{0};
  std::atomic<bool> caller_ran{false};
  const auto caller = std::this_thread::get_id();
  CHECK(pool->Submit(TaskRole::Cpu, [&] {
    caller_ran = std::this_thread::get_id() == caller;
    entered.count_down();
    release.wait();
  }));
  entered.wait();
  CHECK(pool->Submit(TaskRole::Cpu, [&] { second.release(); }));
  CHECK(pool->Submit(TaskRole::IO, [&] { read.release(); }));
  const bool io_progressed = read.try_acquire_for(1s);
  const bool exceeded_cpu_capacity = second.try_acquire_for(100ms);
  release.count_down();
  pool->Drain();
  pool->Close();
  CHECK(io_progressed && !caller_ran);
  CHECK(!exceeded_cpu_capacity);
  CHECK(second.try_acquire());
}
