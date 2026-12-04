// SPDX-License-Identifier: MIT
#include <chrono>
#include <future>
#include <iostream>
#include <latch>
#include <numeric>
#include "array_fixture.h"
#include "query.h"
#include "runtime_factory.h"

int main() try {
  using namespace quixote;
  using namespace quixote::detail;
  using namespace std::chrono_literals;
  auto runtime = MakeTestRuntime({2, 1, 64ULL << 20});
  Session long_session(runtime, 64ULL << 20), short_session(runtime, 48ULL << 20);
  const Schema schema{{{"x", Type::Int64, false}}};
  auto short_plan = short_session.FromTable(Table::FromBatches(schema,
      {FixtureBatch(schema, {{7}})})).Select({Col("x").Sum()});
  std::promise<void> entered, restricted;
  auto before = entered.get_future(), after = restricted.get_future();
  std::latch prepare(1), finish(1);
  int64_t long_sum = 0;
  auto long_query = RuntimeAccess::Start(long_session, [&](QueryState& query, std::size_t) {
    entered.set_value();
    prepare.wait();
    query.RestrictWorkingMemory(1ULL << 20);
    BudgetResource resource(query.budget());
    std::pmr::vector<int64_t> values(4096, 17, &resource);
    long_sum = std::accumulate(values.begin(), values.end(), int64_t{0});
    restricted.set_value();
    finish.wait();
    return InvokeResult::Finished;
  });
  const bool started = before.wait_for(5s) == std::future_status::ready;
  auto short_query = QueryAccess::StartCollect(short_plan, {{}, 1});
  const bool premature = short_query.WaitFor(10ms);
  prepare.count_down();
  const bool prepared = after.wait_for(5s) == std::future_status::ready;
  const bool independent = short_query.WaitFor(1s);
  // The long callback stays running: its completion cannot admit the short query.
  finish.count_down();
  long_query->Wait();
  auto result = short_query.Finish();
  runtime->Close();
  std::cout << "started=" << started << " prepared=" << prepared
            << " premature=" << premature << " independent=" << independent << '\n';
  CHECK(started && prepared && !premature && independent);
  CHECK(long_sum == 69632 && Values(result) == (std::vector<Cell>{7}));
  CHECK(runtime->stats().working_live_bytes == 0);
  CHECK(runtime->stats().active_reserved_bytes == 0);
} catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}
