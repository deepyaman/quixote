// SPDX-License-Identifier: MIT
#include <atomic>
#include <chrono>
#include <future>
#include <iostream>
#include <latch>
#include <memory>
#include <string_view>
#include <thread>
#include "check.h"
#include "runtime.h"
#include "runtime_factory.h"
#include "quixote/error.h"

using namespace quixote;
using namespace quixote::detail;
using namespace std::chrono_literals;

namespace {
enum class Mode { BeforeAccept, AfterAccept, Reject, Throw, ForeignThrow };
struct Control {
  std::atomic<bool> armed{false};
  Mode mode = Mode::BeforeAccept;
  std::latch entered{1}, release{1};
  Executor* delegate = nullptr;
  std::function<void()> error_cleanup;
};
Control* current;
struct Release {
  explicit Release(const std::function<void()>& body) : action(body) {}
  std::function<void()> action;
  ~Release() { action(); }
};
struct OwnedBadAlloc : std::bad_alloc {
  explicit OwnedBadAlloc(const std::function<void()>& action)
      : owner(std::make_shared<Release>(action)) {}
  std::shared_ptr<Release> owner;
};

class PausedSubmission final : public Executor {
 public:
  explicit PausedSubmission(std::size_t count) : pool_(MakeTestExecutor(count)), control_(*current) {
    control_.delegate = pool_.get();
  }
  bool Submit(std::function<void()> body) override {
    if (!control_.armed.exchange(false)) return pool_->Submit(std::move(body));
    bool accepted = false;
    if (control_.mode == Mode::AfterAccept) accepted = pool_->Submit(std::move(body));
    control_.entered.count_down();
    control_.release.wait();
    if (control_.mode == Mode::Reject) return false;
    if (control_.mode == Mode::Throw) throw std::bad_alloc();
    if (control_.mode == Mode::ForeignThrow) throw OwnedBadAlloc(control_.error_cleanup);
    return control_.mode == Mode::AfterAccept ? accepted : pool_->Submit(std::move(body));
  }
  bool TryRunBorrowed(void (*body)(void*) noexcept, void* state) override {
    return pool_->TryRunBorrowed(body, state);
  }
  std::size_t capacity() const noexcept override { return pool_->capacity(); }
  std::size_t metadata_bytes() const noexcept override { return sizeof(*this) + pool_->metadata_bytes(); }
  bool IsWorker() const noexcept override { return pool_->IsWorker(); }
  void Drain() override { pool_->Drain(); }
  void Close() override { pool_->Close(); }
 private:
  std::unique_ptr<Executor> pool_;
  Control& control_;
};
std::unique_ptr<Executor> MakeCpu(std::size_t count) {
  return std::make_unique<PausedSubmission>(count);
}

void Cancellation(Mode mode) {
  Control control;
  current = &control;
  control.mode = mode;
  auto runtime = RuntimeAccess::Make({1, 1, 1 << 20}, MakeCpu);
  Session session(runtime, 4096);
  std::atomic<bool> error_released{false};
  control.error_cleanup = [&] {
    auto other = RuntimeAccess::Start(session, [](QueryState&, std::size_t) { return InvokeResult::Finished; });
    other->Wait();
    error_released = true;
  };
  std::atomic<unsigned> calls{0};
  auto query = RuntimeAccess::Start(session, [&](QueryState&, std::size_t) {
    return ++calls == 1 ? InvokeResult::Waiting : InvokeResult::Finished;
  });
  control.delegate->Drain();
  control.armed = true;
  std::thread wake([&] { query->Wake(); });
  control.entered.wait();
  std::promise<void> cancelled;
  auto result = cancelled.get_future();
  std::thread cancel([&] { query->Cancel(); cancelled.set_value(); });
  const bool cancel_progressed = result.wait_for(2s) == std::future_status::ready;
  control.release.count_down();
  wake.join();
  cancel.join();
  bool cancelled_error = false;
  try { query->Wait(); }
  catch (const EngineError& error) { cancelled_error = error.code() == ErrorCode::Cancelled; }
  auto next = RuntimeAccess::Start(session, [](QueryState&, std::size_t) { return InvokeResult::Finished; });
  next->Wait();
  runtime->Close();
  CHECK(cancel_progressed);
  CHECK(cancelled_error && calls == 1);
  if (mode == Mode::ForeignThrow) CHECK(error_released);
  CHECK(runtime->stats().active_reserved_bytes == 0);
}

void EarlyCompletion() {
  Control control;
  current = &control;
  control.mode = Mode::AfterAccept;
  auto runtime = RuntimeAccess::Make({1, 1, 1 << 20}, MakeCpu);
  Session session(runtime, 4096);
  auto owner = std::make_shared<int>(73);
  std::weak_ptr<int> weak = owner;
  unsigned calls = 0;
  auto query = RuntimeAccess::Start(session, [&, owned = owner](QueryState&, std::size_t) {
    CHECK(*owned == 73);
    return ++calls == 1 ? InvokeResult::Waiting : InvokeResult::Finished;
  });
  owner.reset();
  control.delegate->Drain();
  control.armed = true;
  std::thread wake([&] { query->Wake(); });
  control.entered.wait();
  control.delegate->Drain();
  const bool finished_during_submit = query->WaitFor(0ms);
  const bool owner_during_submit = !weak.expired();
  control.release.count_down();
  wake.join();
  query->Wait();
  runtime->Close();
  CHECK(!finished_during_submit && owner_during_submit);
  CHECK(calls == 2 && weak.expired());
  CHECK(runtime->stats().active_reserved_bytes == 0);
}
}

int main(int argc, char** argv) {
  try {
    CHECK(argc == 2);
    const std::string_view mode(argv[1]);
    if (mode == "cancel") Cancellation(Mode::BeforeAccept);
    else if (mode == "cancel-reject") Cancellation(Mode::Reject);
    else if (mode == "cancel-throw") Cancellation(Mode::Throw);
    else if (mode == "cancel-foreign-error") Cancellation(Mode::ForeignThrow);
    else { CHECK(mode == "early"); EarlyCompletion(); }
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
