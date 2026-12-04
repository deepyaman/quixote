// SPDX-License-Identifier: MIT
#include "check.h"
#include "controlled_source.h"
#include "runtime.h"
#include "runtime_factory.h"
#include "quixote/error.h"
#include <array>
#include <atomic>
#include <latch>
#include <thread>
#ifdef __linux__
#include <sys/resource.h>
#endif

using namespace quixote;
using namespace quixote::detail;
using namespace std::chrono_literals;

int main() {
#ifdef __linux__
  {
    auto runtime = MakeTestRuntime({1, 1, 1024 * 1024});
    Session session(runtime, 16384);
    ControlledCall body;
    auto query = RuntimeAccess::Start(session, [&](QueryState&, std::size_t) {
      body();
      return InvokeResult::Finished;
    });
    body.entered.wait();
    (void)query->WaitFor(0ms);
    (void)query->WaitFor(-1ms);
    rusage before{}, after{};
    const int before_result = getrusage(RUSAGE_THREAD, &before);
    bool unfinished = true;
    for (int i = 0; i < 64; ++i) {
      unfinished &= !query->WaitFor(0ms);
      unfinished &= !query->WaitFor(-1ms);
    }
    const int after_result = getrusage(RUSAGE_THREAD, &after);
    body.release.count_down();
    query->Wait();
    CHECK(before_result == 0 && after_result == 0 && unfinished);
    // An uncontended readiness poll must not park the caller in a timed wait.
    CHECK(after.ru_nvcsw == before.ru_nvcsw);
    CHECK(query->WaitFor(0ms) && query->WaitFor(-1ms));
  }
#endif
  for (bool fail : {false, true}) {
    auto runtime = MakeTestRuntime({1, 1, 1024 * 1024});
    Session session(runtime, 16384);
    ControlledCall io, cleanup;
    auto owner = std::shared_ptr<int>(new int(42), [&](int* value) {
      cleanup();
      delete value;
    });
    auto query = RuntimeAccess::Start(session, [&, owner](QueryState& state, std::size_t index) {
      state.StartIO(index, [&] { io(); });
      return InvokeResult::Waiting;
    });
    owner.reset();
    io.entered.wait();
    if (fail) {
      try { throw EngineError(ErrorCode::IO, "first completion error"); }
      catch (...) { query->Fail(std::current_exception()); }
      query->Cancel();
    } else {
      query->FinishOutput();
    }
    std::latch entered(3);
    std::atomic<int> returned{0};
    std::array<std::jthread, 3> callers;
    for (std::size_t i = 0; i < callers.size(); ++i) {
      callers[i] = std::jthread([&, i] {
        entered.count_down();
        if (i == 2) CHECK(query->WaitFor(5s));
        try { query->Wait(); CHECK(!fail); }
        catch (const EngineError& error) {
          CHECK(fail && error.code() == ErrorCode::IO &&
                std::string(error.what()) == "first completion error");
        }
        ++returned;
      });
    }
    entered.wait();
    const bool early_io = query->WaitFor(1ms) || returned != 0;
    // Another query must complete while this query's accepted I/O is blocked.
    auto independent = RuntimeAccess::Start(session, [](QueryState&, std::size_t) {
      return InvokeResult::Finished;
    });
    independent->Wait();
    io.release.count_down();
    cleanup.entered.wait();
    const bool early_cleanup = query->WaitFor(0ms) || returned != 0;
    cleanup.release.count_down();
    for (auto& caller : callers) caller.join();
    CHECK(!early_io && !early_cleanup);
    CHECK(returned == 3 && query->WaitFor(0ms));
    // Completed handles still reject waits from a worker of their runtime.
    auto worker = RuntimeAccess::Start(session, [&](QueryState&, std::size_t) {
      for (bool timed : {false, true}) {
        bool rejected = false;
        try {
          if (timed) query->WaitFor(0ms);
          else query->Wait();
        } catch (const EngineError& error) {
          rejected = error.code() == ErrorCode::Invalid;
        }
        CHECK(rejected);
      }
      return InvokeResult::Finished;
    });
    worker->Wait();
    CHECK(runtime->stats().active_reserved_bytes == 0);
    CHECK(runtime->stats().working_live_bytes == 0);
  }
}
