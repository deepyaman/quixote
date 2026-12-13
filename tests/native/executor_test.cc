// SPDX-License-Identifier: MIT
#include <atomic>
#include <cerrno>
#include <chrono>
#include <functional>
#include <future>
#include <iostream>
#include <latch>
#include <thread>
#ifndef _WIN32
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "check.h"
#include "executor.h"
#include "runtime_factory.h"
#ifdef QUIXOTE_TEST_TBB
#include <oneapi/tbb/task_arena.h>
#endif

void CapacityAndSettlement(std::size_t workers) {
  auto pool = MakeTestExecutor(workers);
  std::latch entered(workers), release(1);
  std::atomic<int> active{0}, peak{0}, calls{0};
  std::atomic<bool> caller_ran{false};
  const auto caller = std::this_thread::get_id();
  for (std::size_t i = 0; i < workers; ++i) {
    CHECK(pool->Submit([&] {
      if (std::this_thread::get_id() == caller) caller_ran = true;
      auto count = ++active;
      auto old = peak.load();
      while (old < count && !peak.compare_exchange_weak(old, count)) {}
      entered.count_down();
      release.wait();
      --active;
      ++calls;
    }));
  }
  entered.wait();
  for (std::size_t i = 0; i < workers; ++i) CHECK(pool->Submit([&] { ++calls; }));
  bool rejected_ran = false;
  const bool accepted = pool->Submit([&] { rejected_ran = true; });
  release.count_down();
  pool->Drain();
  CHECK(!accepted && !rejected_ran);
  CHECK(!caller_ran && peak == static_cast<int>(workers));
  CHECK(calls == static_cast<int>(2 * workers));
  pool->Close();
  CHECK(!pool->Submit([&] { rejected_ran = true; }));
  CHECK(!rejected_ran);
}

#ifndef QUIXOTE_TEST_TBB
void WakeForLocalAndExternalWork() {
  auto pool = quixote::detail::MakeThreadPool(4);
  for (int round = 0; round < 4; ++round) {
    std::latch started(1), entered(3), release(1);
    std::atomic<int> calls{0};
    auto child = [&] {
      entered.count_down();
      release.wait();
      ++calls;
    };
    CHECK(pool->Submit([&] {
      CHECK(pool->Submit(child));
      CHECK(pool->Submit(child));
      started.count_down();
      release.wait();
    }));
    started.wait();
    CHECK(pool->Submit(child));
    // The owner cannot help. All three peers must wake before any can retire.
    entered.wait();
    release.count_down();
    pool->Drain();
    CHECK(calls == 3);
  }
  pool->Close();
}

#ifndef _WIN32
void CloseInheritedPool() {
  auto pool = quixote::detail::MakeThreadPool(2);
  std::latch entered(1), release(1);
  CHECK(pool->Submit([&] { entered.count_down(); release.wait(); }));
  entered.wait();
  const auto child = fork();
  if (child == 0) {
    pool.reset();
    _exit(0);
  }
  int status = 0;
  pid_t result = -1;
  if (child > 0) {
    do { result = waitpid(child, &status, 0); } while (result < 0 && errno == EINTR);
  }
  release.count_down();
  pool->Drain();
  CHECK(child > 0 && result == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
  bool ran = false;
  CHECK(pool->Submit([&] { ran = true; }));
  pool->Close();
  CHECK(ran);
}
#endif
#endif

void SmallCaptureSettlement() {
  auto pool = MakeTestExecutor(1);
  std::atomic<unsigned> destroyed{0};
  struct Capture {
    std::atomic<unsigned>& destroyed;
    ~Capture() { ++destroyed; }
  };
  auto capture = std::make_shared<Capture>(destroyed);
  CHECK(pool->Submit([capture = std::move(capture)] {}));
  pool->Drain();
  CHECK(destroyed == 1);
}

void SuccessorAndCaptureSettlement() {
  auto pool = MakeTestExecutor(1);
  std::atomic<int> destroyed{0}, calls{0}, rejected_waits{0};
  struct Capture {
    std::atomic<int>& destroyed;
    ~Capture() { ++destroyed; }
  };
  auto capture = std::make_shared<Capture>(destroyed);
  CHECK(pool->Submit([&, capture = std::move(capture)] {
    CHECK(pool->IsWorker());
    try { pool->Drain(); } catch (const std::logic_error&) { ++rejected_waits; }
    try { pool->Close(); } catch (const std::logic_error&) { ++rejected_waits; }
    CHECK(pool->Submit([&] { ++calls; }));
    ++calls;
  }));
  pool->Drain();
  CHECK(!pool->IsWorker());
  CHECK(calls == 2 && destroyed == 1 && rejected_waits == 2);
  CHECK(!pool->Submit({}));
  pool->Close();
  pool->Close();
}

void FinalCaptureSettlement() {
  auto pool = MakeTestExecutor(1);
  std::latch retiring(1), release(1), draining(1);
  std::atomic<int> destroyed{0}, calls{0};
  struct Capture {
    std::latch& retiring;
    std::latch& release;
    std::atomic<int>& destroyed;
    ~Capture() {
      retiring.count_down();
      release.wait();
      ++destroyed;
    }
  };
  auto capture = std::make_shared<Capture>(retiring, release, destroyed);
  CHECK(pool->Submit([&, capture = std::move(capture)] { ++calls; }));
  retiring.wait();
  std::promise<void> settled;
  auto done = settled.get_future();
  std::jthread drainer([&] {
    draining.count_down();
    pool->Drain();
    settled.set_value();
  });
  draining.wait();
  const bool premature = done.wait_for(std::chrono::milliseconds(100)) ==
                         std::future_status::ready;
  release.count_down();
  drainer.join();
  pool->Close();
  CHECK(!premature && calls == 1 && destroyed == 1);
}

void CloseWithQueuedWork() {
  auto pool = MakeTestExecutor(2);
  std::latch entered(2), release(1), closing(1);
  std::atomic<unsigned> calls{0}, destroyed{0};
  struct Capture {
    std::atomic<unsigned>& destroyed;
    ~Capture() { ++destroyed; }
  };
  auto capture = std::make_shared<Capture>(destroyed);
  for (int i = 0; i < 2; ++i) {
    CHECK(pool->Submit([&, capture] {
      entered.count_down();
      release.wait();
      ++calls;
    }));
  }
  entered.wait();
  for (int i = 0; i < 2; ++i) CHECK(pool->Submit([&, capture] { ++calls; }));
  capture.reset();
  std::promise<void> closed;
  auto done = closed.get_future();
  std::jthread closer([&] {
    closing.count_down();
    pool->Close();
    closed.set_value();
  });
  closing.wait();
  const bool premature = done.wait_for(std::chrono::milliseconds(100)) ==
                         std::future_status::ready;
  release.count_down();
  closer.join();
  CHECK(!premature && calls == 4 && destroyed == 1);
  CHECK(!pool->Submit([&] { ++calls; }));
  pool->Drain();
  CHECK(calls == 4);
}

#ifdef QUIXOTE_TEST_TBB
void UnrelatedArenaWorkMakesProgress() {
  auto pool = MakeTestExecutor(1);
  std::atomic<bool> stop{false}, accepted{true};
  std::atomic<unsigned> calls{0};
  std::promise<void> foreign_done;
  auto done = foreign_done.get_future();
  bool foreign_was_worker = true;
  std::function<void()> step = [&] {
    ++calls;
    if (!stop.load() && !pool->Submit(step)) accepted = false;
  };
  CHECK(pool->Submit([&] {
    oneapi::tbb::this_task_arena::enqueue([&] {
      foreign_was_worker = pool->IsWorker();
      stop = true;
      foreign_done.set_value();
    });
    step();
  }));
  const bool progressed = done.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
  stop = true;
  pool->Drain();
  CHECK(done.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
  pool->Close();
  CHECK(progressed && accepted && calls >= 1 && !foreign_was_worker);
}
#endif

int main() {
  try {
    SmallCaptureSettlement();
    CapacityAndSettlement(1);
    CapacityAndSettlement(2);
#ifndef QUIXOTE_TEST_TBB
    WakeForLocalAndExternalWork();
#ifndef _WIN32
    CloseInheritedPool();
#endif
#endif
    SuccessorAndCaptureSettlement();
    FinalCaptureSettlement();
    CloseWithQueuedWork();
#ifdef QUIXOTE_TEST_TBB
    UnrelatedArenaWorkMakesProgress();
#endif
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
