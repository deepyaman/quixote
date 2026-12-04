// SPDX-License-Identifier: MIT
#include "check.h"
#include "runtime_factory.h"
#include "runtime.h"
#include <array>
#include <atomic>
#include <future>
#include <iostream>
#include <latch>
#include <numeric>

int main() try {
  using namespace quixote;
  using namespace quixote::detail;
  auto runtime = MakeTestRuntime({3, 1, 8 << 20});
  Session session(runtime, 1 << 20);
  std::latch peers_entered(2), release_b(1), release_c(1);
  auto b = RuntimeAccess::Start(session, [&](QueryState&, std::size_t) {
    peers_entered.count_down();
    release_b.wait();
    return InvokeResult::Finished;
  });
  auto c = RuntimeAccess::Start(session, [&](QueryState&, std::size_t) {
    peers_entered.count_down();
    release_c.wait();
    return InvokeResult::Finished;
  });
  peers_entered.wait();
  std::latch a_first(1), a_second(1), release_a(1);
  std::array<unsigned, 3> order{};
  std::atomic<unsigned> next{0};
  auto a = RuntimeAccess::Start(session, [&](QueryState&, std::size_t index) {
    if (index == 0) a_first.count_down();
    else {
      order[next.fetch_add(1)] = static_cast<unsigned>(index);
      if (index == 1) a_second.count_down();
    }
    release_a.wait();
    return InvokeResult::Finished;
  }, {}, {}, 3);
  a_first.wait();
  std::promise<int64_t> short_done;
  auto short_value = short_done.get_future();
  auto short_query = RuntimeAccess::Start(session, [&](QueryState& query, std::size_t) {
    order[next.fetch_add(1)] = 9;
    BudgetResource resource(query.budget());
    std::pmr::vector<int64_t> values({10, 20}, &resource);
    short_done.set_value(std::accumulate(values.begin(), values.end(), int64_t{0}));
    return InvokeResult::Finished;
  });
  release_c.count_down();
  c->Wait();
  a_second.wait();
  release_b.count_down();
  b->Wait();
  const bool ran_before_release =
      short_value.wait_for(std::chrono::seconds(1)) == std::future_status::ready;
  // Drain every accepted task before an assertion can throw.
  release_a.count_down();
  a->Wait();
  short_query->Wait();
  CHECK(ran_before_release);
  CHECK(short_value.get() == 30);
  CHECK(next == 3 && order == (std::array<unsigned, 3>{1, 9, 2}));
  const auto stats = runtime->stats();
  CHECK(stats.active_reserved_bytes == 0 && stats.working_live_bytes == 0);
  CHECK(stats.held_bytes == 0 && stats.imported_logical_bytes == 0);
  std::cout << "CPU assignment rotates before unrelated completion can bypass a ready query\n";
} catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}
