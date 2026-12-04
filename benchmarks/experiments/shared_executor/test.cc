// SPDX-License-Identifier: MIT
#include "runtime.h"
#include "runtime_factory.h"
#include "check.h"
#include "quixote/error.h"
#include <array>
#include <atomic>
#include <future>
#include <latch>
#include <limits>
#include <string_view>

using namespace quixote;
using namespace quixote::detail;
using namespace std::chrono_literals;

std::shared_ptr<Runtime> MakeRuntime(RuntimeOptions options, std::size_t workers) {
#ifdef QUIXOTE_SHARED_EXECUTOR_TEST
#ifdef QUIXOTE_TEST_TBB
  return RuntimeAccess::MakeShared(options, workers, MakeTbbExecutor);
#else
  return RuntimeAccess::MakeShared(options, workers, MakeThreadPool);
#endif
#else
  // The control exercises the actual separate pools with the same task limits.
  (void)workers;
  return MakeTestRuntime(options);
#endif
}

std::unique_ptr<Executor> MakeExecutor(std::size_t workers, std::size_t slots) {
#ifdef QUIXOTE_SHARED_EXECUTOR_TEST
#ifdef QUIXOTE_TEST_TBB
  return MakeTbbExecutor(workers, slots);
#else
  return MakeThreadPool(workers, slots);
#endif
#else
  (void)slots;
  return MakeTestExecutor(workers);
#endif
}

void PhysicalBoundAndIdleCapacity() {
  auto runtime = MakeRuntime({2, 1, 1 << 20}, 2);
  Session session(runtime, 64 << 10);
  std::latch io_entered(1), io_release(1), cpu_entered(1), cpu_release(1);
  std::atomic<int> active{0}, peak{0}, cpu_calls{0}, io_steps{0}, self_close_rejected{0};
  std::promise<void> second_cpu;
  auto second = second_cpu.get_future();
  auto enter = [&] {
    const auto now = ++active;
    auto old = peak.load();
    while (old < now && !peak.compare_exchange_weak(old, now)) {}
  };
  auto io = RuntimeAccess::Start(session, [&](QueryState& state, std::size_t index) {
    if (io_steps++ == 0) {
      state.StartIO(index, [&] {
        enter();
        try { runtime->Close(); }
        catch (const EngineError& error) { CHECK(error.code() == ErrorCode::Invalid); ++self_close_rejected; }
        io_entered.count_down();
        io_release.wait();
        --active;
      });
      return InvokeResult::Waiting;
    }
    return InvokeResult::Finished;
  });
  io_entered.wait();
  auto cpu = RuntimeAccess::Start(session, [&](QueryState&, std::size_t) {
    enter();
    if (++cpu_calls == 1) cpu_entered.count_down();
    else second_cpu.set_value();
    cpu_release.wait();
    --active;
    return InvokeResult::Finished;
  }, {}, {}, 2);
  cpu_entered.wait();
  const bool overlapped = second.wait_for(250ms) == std::future_status::ready;
  io_release.count_down();
  const bool reused = second.wait_for(2s) == std::future_status::ready;
  cpu_release.count_down();
  cpu->Wait();
  io->Wait();
  CHECK(!overlapped && reused && peak == 2 && active == 0 && self_close_rejected == 1);
  CHECK(runtime->stats().active_reserved_bytes == 0);
}

void BlockedIoAllowsCpuProgress() {
  auto runtime = MakeRuntime({1, 1, 1 << 20}, 2);
  Session session(runtime, 64 << 10);
  std::array<unsigned, 4> steps{};
  std::latch entered(1), release(1), requested(4);
  std::atomic<int> active{0}, peak{0};
  auto query = RuntimeAccess::Start(session, [&](QueryState& state, std::size_t index) {
    if (steps[index]++ == 0) {
      state.StartIO(index, [&, index] {
        const auto now = ++active;
        auto old = peak.load();
        while (old < now && !peak.compare_exchange_weak(old, now)) {}
        if (index == 0) { entered.count_down(); release.wait(); }
        --active;
      });
      requested.count_down();
      return InvokeResult::Waiting;
    }
    return InvokeResult::Finished;
  }, {}, {}, 4);
  entered.wait();
  requested.wait();
  auto short_query = RuntimeAccess::Start(session, [](QueryState&, std::size_t) {
    return InvokeResult::Finished;
  });
  const bool progressed = short_query->WaitFor(2s);
  const bool premature = query->WaitFor(0ms);
  release.count_down();
  query->Wait();
  short_query->Wait();
  CHECK(progressed && !premature && peak == 1);
  CHECK((steps == std::array<unsigned, 4>{2, 2, 2, 2}));
}

void FailureDrainsIo(bool cancel) {
  auto runtime = MakeRuntime({2, 1, 1 << 20}, 2);
  Session session(runtime, 64 << 10);
  std::array<unsigned, 2> steps{};
  std::latch reading(1), waiting(1), release(1), failed(1);
  std::atomic<bool> trigger{false};
  std::atomic<int> settled{0};
  auto query = RuntimeAccess::Start(session, [&](QueryState& state, std::size_t index) {
    if (index == 0) {
      CHECK(steps[0]++ == 0);
      state.StartIO(0, [&] {
        reading.count_down();
        release.wait();
        ++settled;
        throw EngineError(ErrorCode::IO, "later I/O failure");
      });
      return InvokeResult::Waiting;
    }
    if (steps[1]++ == 0) waiting.count_down();
    if (!trigger) return InvokeResult::Waiting;
    if (cancel) state.Cancel();
    else state.Fail(std::make_exception_ptr(EngineError(ErrorCode::Type, "first failure")));
    failed.count_down();
    return InvokeResult::Finished;
  }, {}, {}, 2);
  reading.wait();
  waiting.wait();
  trigger = true;
  query->Wake();
  failed.wait();
  const bool premature = query->WaitFor(0ms);
  release.count_down();
  std::optional<ErrorCode> error;
  try { query->Wait(); } catch (const EngineError& failure) { error = failure.code(); }
  CHECK(!premature && settled == 1 && steps[0] == 1);
  CHECK(error == (cancel ? ErrorCode::Cancelled : ErrorCode::Type));
  CHECK(runtime->stats().active_reserved_bytes == 0);
  CHECK(runtime->stats().working_live_bytes == 0);
}

void QueueAndRetirement() {
  auto executor = MakeExecutor(2, 3);
  std::latch entered(2), release(1);
  std::atomic<unsigned> calls{0};
  for (int i = 0; i < 2; ++i) CHECK(executor->Submit([&] { entered.count_down(); release.wait(); ++calls; }));
  entered.wait();
  for (int i = 0; i < 3; ++i) CHECK(executor->Submit([&] { ++calls; }));
  CHECK(!executor->Submit([&] { ++calls; }));
  release.count_down();
  executor->Drain();
  CHECK(calls == 5 && executor->capacity() == 2);
  executor->Close();

  executor = MakeExecutor(1, 3);
  std::latch retiring(1), retire_release(1);
  struct Capture {
    std::latch& entered;
    std::latch& release;
    ~Capture() { entered.count_down(); release.wait(); }
  };
  auto capture = std::make_shared<Capture>(retiring, retire_release);
  CHECK(executor->Submit([capture = std::move(capture)] {}));
  retiring.wait();
  for (int i = 0; i < 3; ++i) CHECK(executor->Submit([&] { ++calls; }));
  CHECK(!executor->Submit([&] { ++calls; }));
  retire_release.count_down();
  executor->Drain();
  CHECK(calls == 8);
}

void InvalidSharedLimits() {
#ifdef QUIXOTE_SHARED_EXECUTOR_TEST
  const auto reject = +[](std::size_t, std::size_t) -> std::unique_ptr<Executor> {
    throw std::runtime_error("invalid limits reached the executor factory");
  };
  const std::array<std::pair<RuntimeOptions, std::size_t>, 6> cases{{
    {{0, 1, 65536}, 2}, {{1, 0, 65536}, 2}, {{1, 1, 0}, 2},
    {{1, 1, 65536}, 1}, {{1, 1, 65536}, 3},
    {{std::numeric_limits<std::size_t>::max(), 1, 65536}, 2}}};
  for (const auto& [options, workers] : cases) {
    bool invalid = false;
    try { (void)RuntimeAccess::MakeShared(options, workers, reject); }
    catch (const EngineError& error) { invalid = error.code() == ErrorCode::Invalid; }
    CHECK(invalid);
  }
#endif
}

int main(int argc, char** argv) {
  if (argc > 1 && std::string_view(argv[1]) == "queue") QueueAndRetirement();
  else {
    InvalidSharedLimits();
    PhysicalBoundAndIdleCapacity();
    BlockedIoAllowsCpuProgress();
    FailureDrainsIo(false);
    FailureDrainsIo(true);
    QueueAndRetirement();
  }
}
