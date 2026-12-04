// SPDX-License-Identifier: MIT
#include <atomic>
#include <cstdlib>
#include <latch>
#include <semaphore>
#include <thread>
#include "check.h"
#include "runtime.h"
#include "runtime_factory.h"
#include "task_trace.h"
#include "controlled_source.h"
#include "failing_resource.h"
#include "failing_new.h"
#include "quixote/error.h"

using namespace quixote;
using namespace quixote::detail;
using namespace std::chrono_literals;
struct ObservedExecutor final : Executor {
  explicit ObservedExecutor(std::size_t n) : inner(MakeTestExecutor(n)) {}
  bool Submit(std::function<void()> task) override {
    ++submissions; return inner->Submit(std::move(task));
  }
  bool TryRunBorrowed(void (*task)(void*) noexcept, void* state) override {
    const bool ran = inner->TryRunBorrowed(task, state);
    if (ran) {
      ++borrowed;
      if (auto* pause = after_borrow.exchange(nullptr)) (*pause)();
      if (fail_after_borrow.exchange(false)) FailNewAfter(0);
    }
    return ran;
  }
  std::size_t capacity() const noexcept override { return inner->capacity(); }
  std::size_t metadata_bytes() const noexcept override { return sizeof(*this) + inner->metadata_bytes(); }
  bool IsWorker() const noexcept override { return inner->IsWorker(); }
  void Drain() override { inner->Drain(); }
  void Close() override { inner->Close(); }
  std::unique_ptr<Executor> inner;
  std::atomic<unsigned> submissions{0};
  std::atomic<unsigned> borrowed{0};
  std::atomic<ControlledCall*> after_borrow{nullptr};
  std::atomic<bool> fail_after_borrow{false};
};
ObservedExecutor* cpu;
std::unique_ptr<Executor> MakeCpu(std::size_t n) {
  auto p = std::make_unique<ObservedExecutor>(n); cpu = p.get(); return p;
}
void BasicHandoff() {
  auto runtime = RuntimeAccess::Make({1, 1, 1 << 20}, MakeCpu);
  Session session(runtime, 4096);
  std::latch entered(1), release(1);
  int steps = 0;
  std::thread::id io_thread, resumed_thread;
  auto query = RuntimeAccess::Start(session, [&](QueryState& state, std::size_t index) {
    CHECK(cpu->IsWorker());
    if (steps++ == 0) {
      state.StartIO(index, [&] {
        io_thread = std::this_thread::get_id(); entered.count_down(); release.wait();
      });
      return InvokeResult::Waiting;
    }
    resumed_thread = std::this_thread::get_id();
    return InvokeResult::Finished;
  });
  entered.wait(); cpu->Drain(); release.count_down();
  query->Wait(); cpu->Drain(); runtime->Close();
  CHECK(steps == 2);
  const char* mode = std::getenv("QUIXOTE_RESEARCH_IO_INLINE");
  const bool enabled = !mode || mode[0] == '1';
  CHECK((resumed_thread == io_thread) == enabled);
  CHECK(cpu->submissions == (enabled ? 1 : 2));
  CHECK(cpu->borrowed == (enabled ? 1 : 0));
  CHECK(runtime->stats().working_live_bytes == 0 && runtime->stats().active_reserved_bytes == 0);
}

void CycledLeases() {
  auto runtime = RuntimeAccess::Make({1, 1, 1 << 20}, MakeCpu);
  Session session(runtime, 4096);
  auto resource = std::make_shared<FailingResource>();
  std::latch entered(1), release(1);
  int steps = 0, reads = 0;
  std::thread::id io_thread;
  const char* mode = std::getenv("QUIXOTE_RESEARCH_IO_INLINE");
  const bool enabled = !mode || mode[0] == '1';
  auto query = RuntimeAccess::Start(session, [&](QueryState& state, std::size_t index) {
    CHECK(cpu->IsWorker() && resource->live_bytes == 0);
    if (steps && enabled) CHECK(std::this_thread::get_id() == io_thread);
    if (steps++ == 8) return InvokeResult::Finished;
    auto writable = MutableBuffer::Allocate(state.budget(), 64, 64, resource);
    writable.data()[0] = std::byte{73};
    state.StartIO(index, [&, lease = std::move(writable).Freeze()] {
      CHECK(!cpu->IsWorker() && lease.data()[0] == std::byte{73});
      io_thread = std::this_thread::get_id();
      if (++reads == 1) { entered.count_down(); release.wait(); }
    });
    return InvokeResult::Waiting;
  });
  entered.wait(); cpu->Drain(); release.count_down();
  query->Wait(); runtime->Close();
  CHECK(steps == 9 && reads == 8 && resource->live_bytes == 0);
  CHECK(cpu->submissions == (enabled ? 1 : 9));
  CHECK(cpu->borrowed == (enabled ? 8 : 0));
}

void EarlyRead() {
  auto runtime = RuntimeAccess::Make({2, 1, 1 << 20}, MakeCpu);
  Session session(runtime, 4096);
  ControlledCall first_io;
  std::latch marker_queued(1), marker_entered(1);
  std::atomic<int> steps{0}, active{0}, peak{0};
  std::thread::id io_thread, resumed_thread;
  auto early = RuntimeAccess::Start(session, [&](QueryState& state, std::size_t index) {
    const int n = ++active;
    auto old = peak.load();
    while (old < n && !peak.compare_exchange_weak(old, n)) {}
    if (steps++ == 0) {
      state.StartIO(index, [&] { io_thread = std::this_thread::get_id(); first_io(); });
      marker_entered.wait();
      --active;
      return InvokeResult::Waiting;
    }
    resumed_thread = std::this_thread::get_id();
    --active;
    return InvokeResult::Finished;
  });
  first_io.entered.wait();
  int marker_steps = 0;
  auto marker = RuntimeAccess::Start(session, [&](QueryState& state, std::size_t index) {
    if (marker_steps++ == 0) {
      state.StartIO(index, [&] { CHECK(!cpu->IsWorker()); marker_entered.count_down(); });
      marker_queued.count_down();
      return InvokeResult::Waiting;
    }
    return InvokeResult::Finished;
  });
  marker_queued.wait(); first_io.release.count_down();
  early->Wait(); marker->Wait(); runtime->Close();
  CHECK(steps == 2 && active == 0 && peak == 1);
  CHECK(resumed_thread != io_thread);
}

void CapacityAndOlderQuery() {
  auto runtime = RuntimeAccess::Make({1, 1, 1 << 20}, MakeCpu);
  Session session(runtime, 4096);
  ControlledCall first_io, witness_io, busy_cpu;
  int steps = 0, witness_steps = 0;
  bool resumed = false;
  std::vector<int> order;
  auto waiting = RuntimeAccess::Start(session, [&](QueryState& state, std::size_t index) {
    if (steps++ == 0) {
      state.StartIO(index, [&] { first_io(); });
      return InvokeResult::Waiting;
    }
    resumed = true; order.push_back(1);
    return InvokeResult::Finished;
  });
  first_io.entered.wait(); cpu->Drain();
  auto witness = RuntimeAccess::Start(session, [&](QueryState& state, std::size_t index) {
    if (witness_steps++ == 0) {
      state.StartIO(index, [&] { witness_io(); });
      return InvokeResult::Waiting;
    }
    return InvokeResult::Finished;
  });
  cpu->Drain();
  auto busy = RuntimeAccess::Start(session, [&](QueryState&, std::size_t) {
    busy_cpu(); return InvokeResult::Finished;
  });
  busy_cpu.entered.wait(); first_io.release.count_down(); witness_io.entered.wait();
  // The same I/O worker reached the witness, so the first completion settled.
  CHECK(!resumed && cpu->submissions == 3 && cpu->borrowed == 0);
  auto newer = RuntimeAccess::Start(session, [&](QueryState&, std::size_t) {
    order.push_back(2); return InvokeResult::Finished;
  });
  busy_cpu.release.count_down();
  busy->Wait(); waiting->Wait(); newer->Wait();
  CHECK(order == (std::vector<int>{1, 2}));
  witness_io.release.count_down(); witness->Wait(); runtime->Close();
}

void FailureAndClose() {
  auto runtime = RuntimeAccess::Make({1, 1, 1 << 20}, MakeCpu);
  Session session(runtime, 4096);
  ControlledCall io, resumed;
  std::atomic<int> hooks{0}, rejected_waits{0}, destructed{0};
  int steps = 0;
  auto query = RuntimeAccess::Start(session, [&](QueryState& state, std::size_t index) {
    if (steps++ == 0) {
      state.StartIO(index, [&] { io(); }); return InvokeResult::Waiting;
    }
    CHECK(cpu->IsWorker());
    struct Guard { std::atomic<int>& n; ~Guard() { ++n; } } guard{destructed};
    try { state.WaitFor(0ms); } catch (const EngineError& e) { CHECK(e.code() == ErrorCode::Invalid); ++rejected_waits; }
    try { runtime->Close(); } catch (const EngineError& e) { CHECK(e.code() == ErrorCode::Invalid); ++rejected_waits; }
    resumed();
    throw EngineError(ErrorCode::IO, "later IO error");
  }, {}, [&] { ++hooks; });
  io.entered.wait(); cpu->Drain(); io.release.count_down(); resumed.entered.wait();
  try { throw EngineError(ErrorCode::Type, "first type error"); }
  catch (...) { query->Fail(std::current_exception()); }
  query->Cancel();
  CHECK(!query->WaitFor(0ms) && destructed == 0);
  std::latch closing(1);
  std::thread closer([&] { closing.count_down(); runtime->Close(); });
  closing.wait();
  CHECK(!query->WaitFor(0ms));
  resumed.release.count_down();
  bool correct = false;
  try { query->Wait(); }
  catch (const EngineError& e) { correct = e.code() == ErrorCode::Type && std::string(e.what()) == "first type error"; }
  closer.join();
  CHECK(correct && steps == 2 && hooks == 1 && rejected_waits == 2 && destructed == 1);
  CHECK(runtime->stats().working_live_bytes == 0 && runtime->stats().active_reserved_bytes == 0);
}

void BorrowedCompletionAllowsQueuedSuccessor() {
  const char* mode = std::getenv("QUIXOTE_RESEARCH_IO_INLINE");
  if (mode && mode[0] == '0') return;
  auto runtime = RuntimeAccess::Make({1, 1, 1 << 20}, MakeCpu);
  Session session(runtime, 4096);
  ControlledCall io, cleanup;
  std::thread::id io_thread, cleanup_thread;
  struct Foreign {
    ControlledCall& cleanup; std::thread::id& thread;
    ~Foreign() { thread = std::this_thread::get_id(); cleanup(); }
  };
  int first_steps = 0;
  auto first = RuntimeAccess::Start(session,
      [&, foreign = std::shared_ptr<Foreign>(new Foreign{cleanup, cleanup_thread})]
      (QueryState& state, std::size_t index) {
    if (first_steps++ == 0) {
      state.StartIO(index, [&] { io_thread = std::this_thread::get_id(); io(); });
      return InvokeResult::Waiting;
    }
    return InvokeResult::Finished;
  });
  io.entered.wait(); cpu->Drain(); io.release.count_down(); cleanup.entered.wait();
  CHECK(cleanup_thread == io_thread && !first->WaitFor(0ms));
  int successors = 0;
  auto next = RuntimeAccess::Start(session, [&](QueryState&, std::size_t) {
    return ++successors == 2 ? InvokeResult::Finished : InvokeResult::Ready;
  });
  const bool finished = next->WaitFor(5s);
  bool success = false;
  if (finished) {
    try { next->Wait(); success = true; }
    catch (const EngineError& e) { std::fprintf(stderr, "%s\n", e.what()); }
  }
  cleanup.release.count_down(); first->Wait();
  if (!finished) next->Wait();
  runtime->Close();
  CHECK(success && successors == 2);
}

void OnlyOneTurnAfterRead() {
  auto runtime = RuntimeAccess::Make({1, 1, 1 << 20}, MakeCpu);
  Session session(runtime, 4096);
  ControlledCall io;
  unsigned calls = 0;
  std::thread::id read_thread, second_thread, third_thread;
  auto query = RuntimeAccess::Start(session, [&](QueryState& state, std::size_t index) {
    CHECK(cpu->IsWorker());
    if (++calls == 1) {
      state.StartIO(index, [&] { read_thread = std::this_thread::get_id(); io(); });
      return InvokeResult::Waiting;
    }
    if (calls == 2) {
      second_thread = std::this_thread::get_id();
      return InvokeResult::Ready;
    }
    third_thread = std::this_thread::get_id();
    return InvokeResult::Finished;
  });
  io.entered.wait();
  cpu->Drain();
  io.release.count_down();
  query->Wait();
  runtime->Close();
  const char* mode = std::getenv("QUIXOTE_RESEARCH_IO_INLINE");
  const bool enabled = !mode || mode[0] == '1';
  CHECK(calls == 3 && (second_thread == read_thread) == enabled);
  CHECK(third_thread != read_thread);
  CHECK(cpu->borrowed == (enabled ? 1 : 0));
  CHECK(cpu->submissions == (enabled ? 2 : 3));
}

void PendingReadMakesProgress() {
  auto runtime = RuntimeAccess::Make({2, 1, 1 << 20}, MakeCpu);
  Session session(runtime, 4096);
  ControlledCall first_read, resumed;
  std::binary_semaphore next_read{0};
  unsigned first_calls = 0, next_calls = 0;
  std::thread::id read_thread, resumed_thread;
  auto first = RuntimeAccess::Start(session, [&](QueryState& state, std::size_t index) {
    if (++first_calls == 1) {
      state.StartIO(index, [&] { read_thread = std::this_thread::get_id(); first_read(); });
      return InvokeResult::Waiting;
    }
    resumed_thread = std::this_thread::get_id();
    resumed();
    return InvokeResult::Finished;
  });
  first_read.entered.wait();
  cpu->Drain();
  auto second = RuntimeAccess::Start(session, [&](QueryState& state, std::size_t index) {
    if (++next_calls == 1) {
      state.StartIO(index, [&] { next_read.release(); });
      return InvokeResult::Waiting;
    }
    return InvokeResult::Finished;
  });
  cpu->Drain();
  first_read.release.count_down();
  resumed.entered.wait();
  const bool read_progressed = next_read.try_acquire_for(2s);
  resumed.release.count_down();
  first->Wait();
  second->Wait();
  runtime->Close();
  CHECK(read_progressed && first_calls == 2 && next_calls == 2);
  CHECK(resumed_thread != read_thread);
}

void PendingReadBehindBorrowedWorker() {
  auto runtime = RuntimeAccess::Make({2, 2, 1 << 20}, MakeCpu);
  Session session(runtime, 4096);
  ControlledCall first_read, second_read, first_cpu, second_cpu;
  std::binary_semaphore third_read{0};
  unsigned first_calls = 0, second_calls = 0, third_calls = 0;
  auto first = RuntimeAccess::Start(session, [&](QueryState& state, std::size_t index) {
    if (++first_calls == 1) {
      state.StartIO(index, [&] { first_read(); });
      return InvokeResult::Waiting;
    }
    first_cpu();
    return InvokeResult::Finished;
  });
  first_read.entered.wait();
  auto second = RuntimeAccess::Start(session, [&](QueryState& state, std::size_t index) {
    if (++second_calls == 1) {
      state.StartIO(index, [&] { second_read(); });
      return InvokeResult::Waiting;
    }
    second_cpu();
    return InvokeResult::Finished;
  });
  second_read.entered.wait();
  cpu->Drain();
  first_read.release.count_down();
  first_cpu.entered.wait();
  auto third = RuntimeAccess::Start(session, [&](QueryState& state, std::size_t index) {
    if (++third_calls == 1) {
      state.StartIO(index, [&] { third_read.release(); });
      return InvokeResult::Waiting;
    }
    return InvokeResult::Finished;
  });
  auto marker = RuntimeAccess::Start(session, [](QueryState&, std::size_t) {
    return InvokeResult::Finished;
  });
  marker->Wait();  // The third query has returned its initial CPU grant.
  second_read.release.count_down();
  second_cpu.entered.wait();
  const bool read_progressed_after_carrier = third_read.try_acquire_for(2s);
  first_cpu.release.count_down();
  second_cpu.release.count_down();
  first->Wait(); second->Wait(); third->Wait();
  runtime->Close();
  CHECK(read_progressed_after_carrier && first_calls == 2 && second_calls == 2 && third_calls == 2);
}

void PendingReadDuringPostRetirementCleanup() {
  const char* mode = std::getenv("QUIXOTE_RESEARCH_IO_INLINE");
  if (mode && mode[0] == '0') return;
  auto runtime = RuntimeAccess::Make({2, 2, 1 << 20}, MakeCpu);
  Session active(runtime, 4096), cancelled(runtime, 4096);
  ControlledCall first_read, second_read, returned, first_cleanup, second_cleanup, second_cpu;
  std::thread::id first_io_thread, cleanup_thread;
  struct Foreign {
    ControlledCall& call;
    std::thread::id* thread = nullptr;
    ~Foreign() {
      if (thread) *thread = std::this_thread::get_id();
      call();
    }
  };
  unsigned first_calls = 0, second_calls = 0, pending_calls = 0;
  auto first = RuntimeAccess::Start(active, [&](QueryState& state, std::size_t index) {
    if (++first_calls == 1) {
      state.StartIO(index, [&] {
        first_io_thread = std::this_thread::get_id();
        first_read();
      });
      return InvokeResult::Waiting;
    }
    return InvokeResult::Finished;
  });
  first_read.entered.wait();
  auto second = RuntimeAccess::Start(active, [&](QueryState& state, std::size_t index) {
    if (++second_calls == 1) {
      state.StartIO(index, [&] { second_read(); });
      return InvokeResult::Waiting;
    }
    second_cpu();
    return InvokeResult::Finished;
  });
  second_read.entered.wait();
  cpu->Drain();
  cpu->after_borrow = &returned;
  first_read.release.count_down();
  returned.entered.wait();  // Pause in the real executor's return epilogue.

  auto a = RuntimeAccess::Start(cancelled,
      [owner = std::shared_ptr<Foreign>(new Foreign{first_cleanup})]
      (QueryState&, std::size_t) { return InvokeResult::Waiting; });
  auto b = RuntimeAccess::Start(cancelled,
      [owner = std::shared_ptr<Foreign>(new Foreign{second_cleanup, &cleanup_thread})]
      (QueryState&, std::size_t) { return InvokeResult::Waiting; });
  cpu->Drain();
  std::binary_semaphore read{0};
  std::latch queued(1);
  auto pending = RuntimeAccess::Start(active, [&](QueryState& state, std::size_t index) {
    if (++pending_calls == 1) {
      state.StartIO(index, [&] { read.release(); });
      queued.count_down();
      return InvokeResult::Waiting;
    }
    return InvokeResult::Finished;
  });
  queued.wait();
  cpu->Drain();
  std::thread canceller([&] { cancelled.Cancel(); });
  first_cleanup.entered.wait();  // Both queries are terminal; one cleanup is held.
  returned.release.count_down();
  second_cleanup.entered.wait();
  second_read.release.count_down();
  second_cpu.entered.wait();
  const bool read_progressed_after_cleanup = read.try_acquire_for(2s);
  first_cleanup.release.count_down();
  second_cleanup.release.count_down();
  second_cpu.release.count_down();
  canceller.join();
  first->Wait(); second->Wait(); pending->Wait();
  for (auto& query : {a, b}) {
    bool cancelled_error = false;
    try { query->Wait(); }
    catch (const EngineError& error) { cancelled_error = error.code() == ErrorCode::Cancelled; }
    CHECK(cancelled_error);
  }
  runtime->Close();
  CHECK(cleanup_thread == first_io_thread);
  CHECK(read_progressed_after_cleanup);
  CHECK(first_calls == 2 && second_calls == 2 && pending_calls == 2);
}

void PendingReadDuringExceptionRelease() {
  const char* mode = std::getenv("QUIXOTE_RESEARCH_IO_INLINE");
  if (mode && mode[0] == '0') return;
  auto runtime = RuntimeAccess::Make({2, 2, 1 << 20}, MakeCpu);
  Session session(runtime, 4096);
  ControlledCall first_read, second_read, returned, cleanup, second_cpu;
  std::thread::id first_io_thread, cleanup_thread;
  struct Foreign {
    ControlledCall& call;
    std::thread::id& thread;
    ~Foreign() { thread = std::this_thread::get_id(); call(); }
  };
  struct HeldError : EngineError {
    explicit HeldError(std::shared_ptr<Foreign> value)
        : EngineError(ErrorCode::IO, "held failure"), owner(std::move(value)) {}
    std::shared_ptr<Foreign> owner;
  };
  unsigned first_calls = 0, second_calls = 0, pending_calls = 0;
  auto first = RuntimeAccess::Start(session,
      [&, owner = std::shared_ptr<Foreign>(new Foreign{cleanup, cleanup_thread})]
      (QueryState& state, std::size_t index) -> InvokeResult {
    if (++first_calls == 1) {
      state.StartIO(index, [&] {
        first_io_thread = std::this_thread::get_id();
        first_read();
      });
      return InvokeResult::Waiting;
    }
    throw HeldError(owner);
  });
  first_read.entered.wait();
  auto second = RuntimeAccess::Start(session, [&](QueryState& state, std::size_t index) {
    if (++second_calls == 1) {
      state.StartIO(index, [&] { second_read(); });
      return InvokeResult::Waiting;
    }
    second_cpu();
    return InvokeResult::Finished;
  });
  second_read.entered.wait();
  cpu->Drain();
  cpu->after_borrow = &returned;
  first_read.release.count_down();
  returned.entered.wait();
  bool first_failed = false;
  try { first->Wait(); }
  catch (const EngineError& error) { first_failed = error.code() == ErrorCode::IO; }
  first.reset();  // The executor's capture now owns the stored exception.
  std::binary_semaphore read{0};
  std::latch queued(1);
  auto pending = RuntimeAccess::Start(session, [&](QueryState& state, std::size_t index) {
    if (++pending_calls == 1) {
      state.StartIO(index, [&] { read.release(); });
      queued.count_down();
      return InvokeResult::Waiting;
    }
    return InvokeResult::Finished;
  });
  queued.wait();
  cpu->Drain();
  returned.release.count_down();
  cleanup.entered.wait();
  second_read.release.count_down();
  second_cpu.entered.wait();
  const bool read_progressed_after_exception = read.try_acquire_for(2s);
  cleanup.release.count_down();
  second_cpu.release.count_down();
  second->Wait(); pending->Wait();
  runtime->Close();
  CHECK(first_failed && cleanup_thread == first_io_thread);
  CHECK(read_progressed_after_exception);
  CHECK(first_calls == 2 && second_calls == 2 && pending_calls == 2);
}

void FailedReplacementReadReleasesSlot() {
  const char* mode = std::getenv("QUIXOTE_RESEARCH_IO_INLINE");
  if (mode && mode[0] == '0') return;
  auto runtime = RuntimeAccess::Make({1, 1, 1 << 20}, MakeCpu);
  Session session(runtime, 4096);
  ControlledCall initial_read, returned;
  unsigned calls = 0;
  auto first = RuntimeAccess::Start(session, [&](QueryState& state, std::size_t index) {
    if (++calls == 1) {
      state.StartIO(index, [&] { initial_read(); });
      return InvokeResult::Waiting;
    }
    return InvokeResult::Finished;
  });
  initial_read.entered.wait();
  cpu->Drain();
  cpu->after_borrow = &returned;
  cpu->fail_after_borrow = true;
  initial_read.release.count_down();
  returned.entered.wait();
  std::atomic<int> failures{0};
  struct ResetAllocation {
    std::atomic<int>& failures;
    ~ResetAllocation() {
      failures = FailedNewCount();
      FailNewAfter(-1);
    }
  };
  std::latch queued(1);
  unsigned failed_calls = 0, failed_reads = 0;
  auto failed = RuntimeAccess::Start(session,
      [&, owner = std::shared_ptr<ResetAllocation>(new ResetAllocation{failures})]
      (QueryState& state, std::size_t index) {
    if (++failed_calls == 1) {
      state.StartIO(index, [&, owner] { ++failed_reads; });
      queued.count_down();
      return InvokeResult::Waiting;
    }
    return InvokeResult::Finished;
  });
  queued.wait();
  cpu->Drain();
  returned.release.count_down();
  bool allocation_error = false;
  try { failed->Wait(); }
  catch (const std::bad_alloc&) { allocation_error = true; }
  first->Wait();
  unsigned next_calls = 0, next_reads = 0;
  auto next = RuntimeAccess::Start(session, [&](QueryState& state, std::size_t index) {
    if (++next_calls == 1) {
      state.StartIO(index, [&] { ++next_reads; });
      return InvokeResult::Waiting;
    }
    return InvokeResult::Finished;
  });
  const bool next_finished = next->WaitFor(2s);
  if (!next_finished) next->Cancel();
  try { next->Wait(); }
  catch (const EngineError& error) { CHECK(!next_finished && error.code() == ErrorCode::Cancelled); }
  runtime->Close();
  CHECK(allocation_error && failures > 0 && failed_calls == 1 && failed_reads == 0);
  CHECK(next_finished && next_calls == 2 && next_reads == 1);
  CHECK(runtime->stats().working_live_bytes == 0 && runtime->stats().active_reserved_bytes == 0);
}

int main() {
  QUIXOTE_TRACE(const char* directory = std::getenv("QUIXOTE_TASK_TRACE_DIR");
    task_trace::Recorder recorder(directory ? directory : "", 65536);
    recorder.Start();)
  BasicHandoff(); CycledLeases(); EarlyRead(); CapacityAndOlderQuery(); FailureAndClose();
  BorrowedCompletionAllowsQueuedSuccessor();
  OnlyOneTurnAfterRead(); PendingReadMakesProgress();
  PendingReadBehindBorrowedWorker();
  PendingReadDuringPostRetirementCleanup();
  PendingReadDuringExceptionRelease();
  FailedReplacementReadReleasesSlot();
  QUIXOTE_TRACE(if (recorder.enabled()) recorder.Save();)
}
