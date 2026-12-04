// SPDX-License-Identifier: MIT
#include <latch>
#include <memory>
#include <semaphore>
#include <thread>
#include <utility>

#include "check.h"
#include "controlled_source.h"
#include "runtime.h"
#include "runtime_factory.h"

using namespace quixote;
using namespace quixote::detail;
using namespace std::chrono_literals;

// Observe completion of controlled CPU setup without draining blocked I/O.
thread_local std::latch* returned_turn = nullptr;
class ObservedExecutor final : public Executor {
 public:
  explicit ObservedExecutor(std::size_t n) : inner_(MakeTestExecutor(n)) {}
  bool Submit(std::function<void()> task) override {
    return inner_->Submit([task = std::move(task)]() mutable {
      returned_turn = nullptr;
      task();
      task = {};
      if (auto* done = std::exchange(returned_turn, nullptr)) done->count_down();
    });
  }
  bool TryRunBorrowed(void (*task)(void*) noexcept, void* state) override {
    return inner_->TryRunBorrowed(task, state);
  }
  std::size_t capacity() const noexcept override { return inner_->capacity(); }
  std::size_t metadata_bytes() const noexcept override {
    return sizeof(*this) + inner_->metadata_bytes();
  }
  bool IsWorker() const noexcept override { return inner_->IsWorker(); }
  void Drain() override { inner_->Drain(); }
  void Close() override { inner_->Close(); }
 private:
  std::unique_ptr<Executor> inner_;
};
std::unique_ptr<Executor> MakeObserved(std::size_t n) {
  return std::make_unique<ObservedExecutor>(n);
}

int main() {
  auto runtime = RuntimeAccess::Make({2, 2, 1 << 20}, MakeObserved);
  Session session(runtime, 4096);
  for (unsigned round = 0; round != 2; ++round) {
    ControlledCall first_read, second_read, continued_cpu;
    std::latch setup(3);
    std::binary_semaphore read{0};
    std::thread::id read_thread, cpu_thread;
    unsigned first_calls = 0, second_calls = 0, pending_calls = 0;
    auto first = RuntimeAccess::Start(session, [&](QueryState& query, std::size_t index) {
      if (++first_calls == 1) {
        returned_turn = &setup;
        query.StartIO(index, [&] {
          read_thread = std::this_thread::get_id();
          first_read();
        });
        return InvokeResult::Waiting;
      }
      cpu_thread = std::this_thread::get_id();
      continued_cpu();
      return InvokeResult::Finished;
    });
    first_read.entered.wait();
    auto second = RuntimeAccess::Start(session, [&](QueryState& query, std::size_t index) {
      if (++second_calls == 1) {
        returned_turn = &setup;
        query.StartIO(index, [&] { second_read(); });
        return InvokeResult::Waiting;
      }
      return InvokeResult::Finished;
    });
    second_read.entered.wait();
    auto pending = RuntimeAccess::Start(session, [&](QueryState& query, std::size_t index) {
      if (++pending_calls == 1) {
        returned_turn = &setup;
        query.StartIO(index, [&] { read.release(); });
        return InvokeResult::Waiting;
      }
      return InvokeResult::Finished;
    });
    setup.wait();
    first_read.release.count_down();
    continued_cpu.entered.wait();
    const bool continued_on_read_worker = cpu_thread == read_thread;
    const bool read_progressed_while_both_held = read.try_acquire_for(2s);
    continued_cpu.release.count_down();
    second_read.release.count_down();
    first->Wait(); second->Wait(); pending->Wait();
    CHECK(continued_on_read_worker);
    CHECK(read_progressed_while_both_held);
    CHECK(first_calls == 2 && second_calls == 2 && pending_calls == 2);
  }
  runtime->Close();
  CHECK(runtime->stats().working_live_bytes == 0);
  CHECK(runtime->stats().active_reserved_bytes == 0);
}
