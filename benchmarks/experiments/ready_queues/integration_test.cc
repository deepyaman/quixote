// SPDX-License-Identifier: MIT
#include "check.h"
#include "runtime_factory.h"
#include "runtime.h"
#include "quixote/error.h"
#include <array>
#include <atomic>
#include <future>
#include <iostream>
#include <latch>
#include <numeric>
#include <string_view>

using namespace quixote;
using namespace quixote::detail;

void CheckDrained(const std::shared_ptr<Runtime>& runtime) {
  const auto stats = runtime->stats();
  CHECK(stats.active_reserved_bytes == 0 && stats.working_live_bytes == 0);
  CHECK(stats.held_bytes == 0 && stats.imported_logical_bytes == 0);
}

void FirstCpuBeforeExtraAssignment() {
  auto runtime = MakeTestRuntime({3, 1, 8 << 20});
  Session session(runtime, 1 << 20);
  std::latch b_entered(1), release_b(1), a_entered(2), release_a(1);
  auto b = RuntimeAccess::Start(session, [&](QueryState&, std::size_t) {
    b_entered.count_down();
    release_b.wait();
    return InvokeResult::Finished;
  });
  b_entered.wait();
  std::array<unsigned, 2> order{};
  std::atomic<unsigned> next{0};
  auto a = RuntimeAccess::Start(session, [&](QueryState&, std::size_t index) {
    if (index < 2) a_entered.count_down();
    else order[next.fetch_add(1)] = 2;
    release_a.wait();
    return InvokeResult::Finished;
  }, {}, {}, 3);
  a_entered.wait();
  std::promise<int64_t> done;
  auto value = done.get_future();
  auto first = RuntimeAccess::Start(session, [&](QueryState& query, std::size_t) {
    order[next.fetch_add(1)] = 9;
    BudgetResource resource(query.budget());
    std::pmr::vector<int64_t> values({10, 20}, &resource);
    done.set_value(std::accumulate(values.begin(), values.end(), int64_t{0}));
    return InvokeResult::Finished;
  });
  release_b.count_down();
  b->Wait();
  const bool first_ran = value.wait_for(std::chrono::seconds(1)) == std::future_status::ready;
  release_a.count_down();
  a->Wait();
  first->Wait();
  CHECK(first_ran);
  CHECK(value.get() == 30);
  CHECK(next == 2 && order == (std::array<unsigned, 2>{9, 2}));
  CheckDrained(runtime);
}

void CancelQueuedCpuAndDropOwner() {
  auto runtime = MakeTestRuntime({1, 1, 8 << 20});
  Session session(runtime, 1 << 20);
  std::latch entered(1), release(1);
  auto blocker = RuntimeAccess::Start(session, [&](QueryState&, std::size_t) {
    entered.count_down();
    release.wait();
    return InvokeResult::Finished;
  });
  entered.wait();
  std::atomic<unsigned> cancelled_calls{0}, live_calls{0};
  auto cancelled = RuntimeAccess::Start(session, [&](QueryState&, std::size_t) {
    ++cancelled_calls;
    return InvokeResult::Finished;
  }, {}, {}, 3);
  cancelled->Cancel();
  bool cancelled_error = false;
  try { cancelled->Wait(); }
  catch (const EngineError& error) { cancelled_error = error.code() == ErrorCode::Cancelled; }
  cancelled.reset();
  auto live = RuntimeAccess::Start(session, [&](QueryState&, std::size_t) {
    ++live_calls;
    return InvokeResult::Finished;
  });
  release.count_down();
  blocker->Wait();
  live->Wait();
  CHECK(cancelled_error && cancelled_calls == 0 && live_calls == 1);
  CheckDrained(runtime);
}

void CancelPendingIoAndWakeBeforeSuspension() {
  auto runtime = MakeTestRuntime({1, 1, 8 << 20});
  Session session(runtime, 1 << 20);
  std::latch io_entered(1), io_release(1), pending_entered(1), live_io_finished(1);
  unsigned blocker_calls = 0;
  auto blocker = RuntimeAccess::Start(session, [&](QueryState& query, std::size_t index) {
    if (++blocker_calls != 1) return InvokeResult::Finished;
    query.StartIO(index, [&] { io_entered.count_down(); io_release.wait(); });
    return InvokeResult::Waiting;
  });
  io_entered.wait();
  std::atomic<unsigned> cancelled_io{0}, live_io{0};
  auto token = std::make_shared<int>(7);
  std::weak_ptr<int> retained = token;
  auto cancelled = RuntimeAccess::Start(session, [&, token](QueryState& query, std::size_t index) {
    query.StartIO(index, [&, token] { ++cancelled_io; });
    pending_entered.count_down();
    return InvokeResult::Waiting;
  });
  token.reset();
  pending_entered.wait();
  cancelled->Cancel();
  bool cancelled_error = false;
  try { cancelled->Wait(); }
  catch (const EngineError& error) { cancelled_error = error.code() == ErrorCode::Cancelled; }
  cancelled.reset();
  unsigned live_calls = 0;
  int64_t value = 0;
  auto live = RuntimeAccess::Start(session, [&](QueryState& query, std::size_t index) {
    if (++live_calls != 1) return InvokeResult::Finished;
    query.StartIO(index, [&query, &live_io, &value, &live_io_finished] {
      ++live_io;
      value = 7;
      query.Wake();
      query.Wake();
      live_io_finished.count_down();
    });
    live_io_finished.wait();
    return InvokeResult::Waiting;
  });
  io_release.count_down();
  blocker->Wait();
  live->Wait();
  CHECK(cancelled_error && cancelled_io == 0 && retained.expired());
  CHECK(live_io == 1 && live_calls == 2 && value == 7 && blocker_calls == 2);
  CheckDrained(runtime);
}

int main(int argc, char** argv) try {
  const std::string_view mode = argc == 2 ? argv[1] : "all";
  if (argc > 2 || (mode != "all" && mode != "first" && mode != "lifetime"))
    throw std::runtime_error("expected all, first or lifetime");
  std::cout << "query_state_bytes=" << sizeof(QueryState) << '\n';
  if (mode != "lifetime") FirstCpuBeforeExtraAssignment();
  if (mode != "first") {
    CancelQueuedCpuAndDropOwner();
    CancelPendingIoAndWakeBeforeSuspension();
  }
  std::cout << "ready-query progress, ownership and wake checks passed\n";
} catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}
