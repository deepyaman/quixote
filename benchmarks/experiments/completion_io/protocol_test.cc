// SPDX-License-Identifier: MIT
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <iostream>
#include <latch>
#include <memory>
#include <mutex>
#include <string_view>
#include <unistd.h>
#include "check.h"
#include "controlled_source.h"
#include "runtime_factory.h"
#include "runtime.h"
#include "quixote/error.h"

using namespace quixote;
using namespace quixote::detail;
using namespace std::chrono_literals;

struct ManualIO : IOExecutor {
  explicit ManualIO(std::size_t count) : inner(MakeThreadPool(count)) {}
  bool Submit(std::function<void()> body) override { return inner->Submit(std::move(body)); }
  bool SubmitRequest(IORequest& request) override {
    if (reject == 1) return false;
    if (reject == 2) throw EngineError(ErrorCode::IO, "injected submission failure");
    std::lock_guard lock(mutex);
    CHECK(request.complete);
    if (requests.size() == capacity()) return false;
    requests.push_back(&request);
    ++submitted;
    changed.notify_all();
    return true;
  }
  std::size_t capacity() const noexcept override { return inner->capacity(); }
  std::size_t metadata_bytes() const noexcept override { return sizeof(*this) + inner->metadata_bytes(); }
  bool IsWorker() const noexcept override { return inner->IsWorker(); }
  void Drain() override {
    std::unique_lock lock(mutex);
    changed.wait(lock, [&] { return requests.empty() && delivering == 0; });
    lock.unlock();
    inner->Drain();
  }
  void Close() override { Drain(); inner->Close(); }
  void WaitFor(std::size_t count) {
    std::unique_lock lock(mutex);
    changed.wait(lock, [&] { return requests.size() == count; });
  }
  void Complete(std::exception_ptr error = {}) {
    IORequest* request;
    {
      std::lock_guard lock(mutex);
      CHECK(!requests.empty());
      request = requests.front();
      requests.pop_front();
      ++delivering;
    }
    std::function<void(std::exception_ptr)> done;
    done.swap(request->complete);
    done(std::move(error));  // Completion can delete the request.
    {
      std::lock_guard lock(mutex);
      --delivering;
      changed.notify_all();
    }
  }
  std::unique_ptr<Executor> inner;
  std::mutex mutex;
  std::condition_variable changed;
  std::deque<IORequest*> requests;
  int reject = 0, submitted = 0, delivering = 0;
};
ManualIO* manual = nullptr;
std::unique_ptr<IOExecutor> MakeManual(std::size_t count) {
  auto value = std::make_unique<ManualIO>(count);
  manual = value.get();
  return value;
}
struct Request : IORequest { void Perform() override {} };

bool Failed(const std::shared_ptr<QueryState>& query, ErrorCode code) {
  try { query->Wait(); }
  catch (const EngineError& error) { return error.code() == code; }
  return false;
}
std::exception_ptr IOError() {
  try { throw EngineError(ErrorCode::IO, "late I/O failure"); }
  catch (...) { return std::current_exception(); }
}

void BasicRead() {
  auto close = [](std::FILE* value) { std::fclose(value); };
  std::unique_ptr<std::FILE, decltype(close)> file(std::tmpfile(), close);
  CHECK(file);
  CHECK(std::fwrite("abcdefghijklmnop", 1, 16, file.get()) == 16);
  CHECK(std::fflush(file.get()) == 0);
  struct Read : IORequest {
    int fd;
    std::array<char, 7> bytes{};
    std::atomic<int> calls{0};
    void Perform() override {
      ++calls;
      CHECK(::pread(fd, bytes.data(), 4, 2) == 4);
      CHECK(::pread(fd, bytes.data() + 4, 3, 11) == 3);
    }
  } request;
  request.fd = ::fileno(file.get());
  auto runtime = MakeTestRuntime({1, 1, 8 << 20});
  Session session(runtime, 1 << 20);
  int invocations = 0;
  auto query = RuntimeAccess::Start(session, [&](QueryState& state, std::size_t context) {
    if (++invocations == 1) {
      state.StartIO(context, request);
      return InvokeResult::Waiting;
    }
    CHECK(std::memcmp(request.bytes.data(), "cdeflmn", 7) == 0);
    return InvokeResult::Finished;
  });
  query->Wait();
  CHECK(request.calls == 1 && invocations == 2 && !request.complete);
  CHECK(runtime->stats().working_live_bytes == 0 && runtime->stats().active_reserved_bytes == 0);
}

void EarlyCompletionNeverOverlapsContext() {
  Request request;
  auto runtime = RuntimeAccess::Make({2, 1, 8 << 20}, MakeTestExecutor, MakeManual);
  Session session(runtime, 1 << 20);
  ControlledCall running;
  std::atomic<int> invocations{0};
  auto query = RuntimeAccess::Start(session, [&](QueryState& state, std::size_t context) {
    if (++invocations == 1) {
      state.StartIO(context, request);
      running();
      return InvokeResult::Waiting;
    }
    return InvokeResult::Finished;
  });
  running.entered.wait();
  manual->WaitFor(1);
  manual->Complete();
  auto barrier = RuntimeAccess::Start(session, [](QueryState&, std::size_t) {
    return InvokeResult::Finished;
  }, 65536);
  barrier->Wait();  // A spare CPU really progresses while the original invocation is held.
  CHECK(invocations == 1 && !query->WaitFor(0ms));
  running.release.count_down();
  query->Wait();
  CHECK(invocations == 2 && !request.complete);
}

void CapacityAndCancelledPendingLoan() {
  Request first, reused;
  auto runtime = RuntimeAccess::Make({1, 1, 8 << 20}, MakeTestExecutor, MakeManual);
  Session session(runtime, 1 << 20);
  int left = 0;
  auto active = RuntimeAccess::Start(session, [&](QueryState& state, std::size_t context) {
    if (++left == 1) { state.StartIO(context, first); return InvokeResult::Waiting; }
    return InvokeResult::Finished;
  });
  manual->WaitFor(1);
  std::latch queued(1);
  auto cancelled = RuntimeAccess::Start(session, [&](QueryState& state, std::size_t context) {
    state.StartIO(context, reused);
    queued.count_down();
    return InvokeResult::Waiting;
  });
  queued.wait();
  CHECK(manual->submitted == 1);  // The second request cannot exceed I/O1.
  cancelled->Cancel();
  CHECK(Failed(cancelled, ErrorCode::Cancelled) && !reused.complete);
  int right = 0;
  auto retry = RuntimeAccess::Start(session, [&](QueryState& state, std::size_t context) {
    if (++right == 1) { state.StartIO(context, reused); return InvokeResult::Waiting; }
    return InvokeResult::Finished;
  });
  manual->Complete();
  active->Wait();
  manual->WaitFor(1);
  manual->Complete();
  retry->Wait();
  CHECK(left == 2 && right == 2 && manual->submitted == 2 && !reused.complete);
  CHECK(runtime->stats().working_live_bytes == 0 && runtime->stats().active_reserved_bytes == 0);
}

void SubmissionFailureReleasesLoan() {
  for (int mode : {1, 2}) {
    Request request;
    auto runtime = RuntimeAccess::Make({1, 1, 8 << 20}, MakeTestExecutor, MakeManual);
    Session session(runtime, 1 << 20);
    manual->reject = mode;
    auto failed = RuntimeAccess::Start(session, [&](QueryState& state, std::size_t context) {
      state.StartIO(context, request);
      return InvokeResult::Waiting;
    });
    CHECK(Failed(failed, mode == 1 ? ErrorCode::Internal : ErrorCode::IO) && !request.complete);
    manual->reject = 0;
    int calls = 0;
    auto retry = RuntimeAccess::Start(session, [&](QueryState& state, std::size_t context) {
      if (++calls == 1) { state.StartIO(context, request); return InvokeResult::Waiting; }
      return InvokeResult::Finished;
    });
    manual->WaitFor(1);
    manual->Complete();
    retry->Wait();
    CHECK(calls == 2);
  }
}

void TerminalRequestsDrainAndPreserveFirstError() {
  for (int mode = 0; mode < 3; ++mode) {
    Request request;
    auto runtime = RuntimeAccess::Make({1, 1, 8 << 20}, MakeTestExecutor, MakeManual);
    Session session(runtime, 1 << 20);
    std::atomic<int> calls{0};
    auto query = RuntimeAccess::Start(session, [&](QueryState& state, std::size_t context) {
      ++calls;
      state.StartIO(context, request);
      return InvokeResult::Waiting;
    });
    manual->WaitFor(1);
    if (mode == 0) query->Cancel();
    else query->FinishOutput();
    CHECK(!query->WaitFor(0ms) && runtime->stats().active_reserved_bytes != 0);
    manual->Complete(mode == 2 ? std::exception_ptr{} : IOError());
    if (mode == 2) query->Wait();
    else CHECK(Failed(query, mode == 0 ? ErrorCode::Cancelled : ErrorCode::IO));
    CHECK(calls == 1 && runtime->stats().active_reserved_bytes == 0 && !request.complete);
  }
}

void ExternalCompletionRejectsBlockingWait() {
  Request request;
  auto runtime = RuntimeAccess::Make({1, 1, 8 << 20}, MakeTestExecutor, MakeManual);
  Session session(runtime, 1 << 20);
  bool rejected = false;
  struct Payload {
    std::weak_ptr<QueryState> query;
    bool& rejected;
    explicit Payload(bool& flag) : rejected(flag) {}
    ~Payload() {
      try { query.lock()->WaitFor(0ms); }
      catch (const EngineError& error) { rejected = error.code() == ErrorCode::Invalid; }
    }
  };
  auto payload = std::make_shared<Payload>(rejected);
  auto query = RuntimeAccess::Start(session, [&, payload](QueryState& state, std::size_t context) {
    state.StartIO(context, request);
    return InvokeResult::Finished;
  });
  payload->query = query;
  manual->WaitFor(1);
  auto barrier = RuntimeAccess::Start(session, [](QueryState&, std::size_t) {
    return InvokeResult::Finished;
  }, 65536);
  barrier->Wait();
  payload.reset();
  manual->Complete();  // Foreign capture teardown happens on this external thread.
  query->Wait();
  CHECK(rejected);
}

int main(int argc, char** argv) {
  try {
    if (argc == 2 && std::string_view(argv[1]) == "external-wait") {
      ExternalCompletionRejectsBlockingWait();
      return 0;
    }
    BasicRead();
    EarlyCompletionNeverOverlapsContext();
    CapacityAndCancelledPendingLoan();
    SubmissionFailureReleasesLoan();
    TerminalRequestsDrainAndPreserveFirstError();
    ExternalCompletionRejectsBlockingWait();
  }
  catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
