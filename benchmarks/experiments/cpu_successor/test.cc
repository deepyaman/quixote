// SPDX-License-Identifier: MIT
#include <atomic>
#include <chrono>
#include <functional>
#include <future>
#include <latch>
#include <memory>
#include <semaphore>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>
#ifdef QUIXOTE_TEST_TBB
#include <oneapi/tbb/global_control.h>
#endif

#include "check.h"
#include "controlled_source.h"
#include "runtime.h"
#include "runtime_factory.h"

using namespace quixote;
using namespace quixote::detail;
using namespace std::chrono_literals;

void CleanupBeforeEntry() {
  auto pool = MakeTestExecutor(1);
  std::latch retiring(1), release(1);
  std::atomic<bool> destroyed{false}, accepted{false}, consumed{false}, valid{false};
  std::atomic<unsigned> calls{0};
  const auto caller = std::this_thread::get_id();
  std::thread::id worker;
  std::function<void()> next = [&] {
    valid = destroyed && pool->IsWorker() && std::this_thread::get_id() == worker &&
            std::this_thread::get_id() != caller;
    ++calls;
  };
  // A caller cannot consume a function by requesting local dispatch.
  CHECK(!pool->TrySubmitNext(next));
  CHECK(next);
  struct Capture {
    std::latch& retiring;
    std::latch& release;
    std::atomic<bool>& destroyed;
    ~Capture() { retiring.count_down(); release.wait(); destroyed = true; }
  };
  auto capture = std::make_shared<Capture>(retiring, release, destroyed);
  CHECK(pool->Submit(TaskRole::Cpu, [&, capture = std::move(capture)] {
    worker = std::this_thread::get_id();
    accepted = pool->TrySubmitNext(next);
    consumed = !next;
  }));
  retiring.wait();
  auto draining = std::async(std::launch::async, [&] { pool->Drain(); });
  const bool premature = calls != 0 || draining.wait_for(100ms) == std::future_status::ready;
  release.count_down();
  draining.get();
  pool->Close();
  CHECK(accepted && consumed);
  CHECK(!premature && destroyed && valid && calls == 1);
}

void OlderAcceptedWork() {
  auto pool = MakeTestExecutor(1);
  std::latch entered(1), release(1);
  std::vector<unsigned> order;
  std::atomic<bool> accepted{true};
  std::function<void()> next = [&] { order.push_back(3); };
  CHECK(pool->Submit(TaskRole::Cpu, [&] {
    order.push_back(1);
    entered.count_down();
    release.wait();
    accepted = pool->TrySubmitNext(next);
  }));
  entered.wait();
  CHECK(pool->Submit(TaskRole::Cpu, [&] { order.push_back(2); }));
  release.count_down();
  pool->Drain();
  CHECK(!accepted && next);
  CHECK(order == (std::vector<unsigned>{1, 2}));
  next();
  CHECK(order == (std::vector<unsigned>{1, 2, 3}));
  pool->Close();
}

class ObservedExecutor final : public Executor {
 public:
  explicit ObservedExecutor(std::size_t workers) : inner(MakeTestExecutor(workers)) {}
  std::function<void()> Wrap(TaskRole role, std::function<void()> body) {
    return [this, role, body = std::move(body)]() mutable {
      auto previous = std::exchange(active_role, role);
      body();
      body = {};
      if (role == TaskRole::Cpu && setup && !setup_returned.exchange(true)) setup->count_down();
      active_role = previous;
    };
  }
  bool Submit(TaskRole role, std::function<void()> body) override {
    if (role == TaskRole::Cpu) ++queued;
    return inner->Submit(role, Wrap(role, std::move(body)));
  }
  bool TrySubmitNext(std::function<void()>& body) override {
    if (active_role != TaskRole::Cpu) io_next = true;
    auto wrapped = Wrap(TaskRole::Cpu, body);
    if (!inner->TrySubmitNext(wrapped)) return false;
    body = {};
    ++local;
    return true;
  }
  bool TryRunBorrowed(void (*task)(void*) noexcept, void* state) override {
    return inner->TryRunBorrowed(task, state);
  }
  std::size_t capacity() const noexcept override { return inner->capacity(); }
  std::size_t metadata_bytes() const noexcept override { return sizeof(*this) + inner->metadata_bytes(); }
  bool IsWorker() const noexcept override { return inner->IsWorker(); }
  void Drain() override { inner->Drain(); }
  void Close() override { inner->Close(); }
  inline static thread_local TaskRole active_role = TaskRole::Cpu;
  std::unique_ptr<Executor> inner;
  std::atomic<unsigned> queued{0}, local{0};
  std::atomic<bool> io_next{false}, setup_returned{false};
  std::latch* setup = nullptr;
};
ObservedExecutor* observer;
std::unique_ptr<Executor> MakeObserved(std::size_t workers) {
  auto result = std::make_unique<ObservedExecutor>(workers);
  observer = result.get();
  return result;
}

void RuntimeDispatch(bool with_io) {
  auto runtime = RuntimeAccess::Make({1, 1, 1 << 20}, MakeObserved);
  Session session(runtime, 4096);
  ControlledCall read;
  std::latch setup(1);
  if (with_io) observer->setup = &setup;
  unsigned calls = 0, borrowed = 0;
  auto query = RuntimeAccess::Start(session, [&](QueryState& state, std::size_t index) {
    if (++calls == 1 && with_io) {
      state.StartIO(index, [&] { read(); });
      return InvokeResult::Waiting;
    }
    if (ObservedExecutor::active_role == TaskRole::IO) ++borrowed;
    return calls == 32 ? InvokeResult::Finished : InvokeResult::Ready;
  });
  if (with_io) {
    read.entered.wait();
    setup.wait();
    read.release.count_down();
  }
  query->Wait();
  runtime->Close();
  CHECK(calls == 32);
  CHECK(observer->local > 0 && observer->queued < 32);
  CHECK(observer->queued + observer->local + borrowed == 32);
  CHECK(!observer->io_next);
  CHECK(borrowed == (with_io ? 1U : 0U));
  CHECK(runtime->stats().working_live_bytes == 0);
  CHECK(runtime->stats().active_reserved_bytes == 0);
}

#ifdef QUIXOTE_TEST_TBB
void AnotherArena() {
  oneapi::tbb::global_control limit(oneapi::tbb::global_control::max_allowed_parallelism, 1);
  auto first = MakeTestExecutor(1), second = MakeTestExecutor(1);
  std::latch entered(1), release(1);
  std::binary_semaphore other{0};
  std::atomic<bool> stop{false}, rejected{false};
  unsigned calls = 0;
  std::function<void()> chain;
  chain = [&] {
    if (++calls == 1) { entered.count_down(); release.wait(); }
    if (stop) return;
    std::function<void()> next = chain;
    if (!first->TrySubmitNext(next) && !first->Submit(TaskRole::Cpu, std::move(next))) rejected = true;
  };
  CHECK(first->Submit(TaskRole::Cpu, chain));
  entered.wait();
  CHECK(second->Submit(TaskRole::Cpu, [&] { other.release(); }));
  const bool unconstrained = other.try_acquire_for(100ms);
  release.count_down();
  const bool progressed = unconstrained || other.try_acquire_for(2s);
  stop = true;
  first->Drain();
  second->Drain();
  first->Close();
  second->Close();
  CHECK(!unconstrained && progressed && !rejected);
  CHECK(calls > 0);
}
#endif

int main(int argc, char** argv) {
  CHECK(argc == 2);
  const std::string_view test(argv[1]);
  if (test == "cleanup") CleanupBeforeEntry();
  else if (test == "queued") OlderAcceptedWork();
  else if (test == "runtime") RuntimeDispatch(false);
  else if (test == "io") RuntimeDispatch(true);
#ifdef QUIXOTE_TEST_TBB
  else if (test == "arenas") AnotherArena();
#endif
  else CHECK(false);
}
