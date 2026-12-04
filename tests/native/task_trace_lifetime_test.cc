// SPDX-License-Identifier: MIT
#include "check.h"
#include "task_trace.h"
#include <chrono>
#include <future>
#include <latch>
#include <thread>

using namespace quixote::detail;

int main(int argc, char** argv) {
  CHECK(argc == 2);
  auto recorder = std::make_unique<task_trace::Recorder>(argv[1], 128);
  recorder->Start();
  std::latch entered(1), release(1), closing(1);
  std::jthread worker([&] {
    task_trace::WorkerScope scope;
    entered.count_down();
    release.wait();
  });
  entered.wait();
  // Failure unwinding can destroy a collector without calling Save().
  std::packaged_task<void()> close([owned = std::move(recorder), &closing]() mutable {
    closing.count_down();
    owned.reset();
  });
  auto completed = close.get_future();
  std::jthread closer(std::move(close));
  closing.wait();
  const bool blocked = completed.wait_for(std::chrono::milliseconds(30)) == std::future_status::timeout;
  release.count_down();
  worker.join();
  closer.join();
  CHECK(blocked);
  completed.get();
}
