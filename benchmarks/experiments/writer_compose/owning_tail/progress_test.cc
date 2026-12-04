// SPDX-License-Identifier: MIT
#include "array_fixture.h"
#include "pipeline.h"
#include "quixote/error.h"
#include "runtime.h"
#include "runtime_factory.h"
#include <chrono>
#include <iostream>
#include <latch>

using namespace quixote;
using namespace quixote::detail;

void FailedPreparedContextIsNeverResumed() {
  auto runtime = MakeTestRuntime({1, 1, 8 << 20});
  Session session(runtime, 8 << 20);
  unsigned calls = 0;
  auto query = RuntimeAccess::Start(session, [&](QueryState& state, std::size_t) {
    ++calls;
    state.RestrictWorkingMemory(0);
    BudgetResource resource(state.budget());
    std::pmr::vector<std::byte> values(&resource);
    values.resize(1);
    return InvokeResult::Ready;
  });
  bool failed_bound = false;
  try { query->Wait(); }
  catch (const EngineError& error) { failed_bound = error.code() == ErrorCode::Internal; }
  query->Wake();
  runtime->Close();
  CHECK(failed_bound && calls == 1);
  CHECK(runtime->stats().working_live_bytes == 0);
  CHECK(runtime->stats().active_reserved_bytes == 0);
}

int main() {
  try {
    FailedPreparedContextIsNeverResumed();
    const Schema schema{{{"x", Type::Int64, false, {}},
                         {"y", Type::Int64, false, {}}}, {}};
    std::vector<Cell> x(64), y(64, 10);
    for (int64_t i = 0; i < 64; ++i) x[i] = i;
    auto runtime = MakeTestRuntime({2, 1, 8 << 20});
    Session session(runtime, 8 << 20);
    auto input = std::make_shared<Input>(Table::FromBatches(schema,
        {FixtureBatch(schema, {x, y})}));
    auto plan = std::make_shared<BoundPlan>(BindSelect(
        BindFilter(BindInput(schema), Col("x").Less(Lit(int64_t{4}))),
        {Col("x").Add(Col("y"))}));
    auto output = std::make_shared<OutputState>();
    std::latch prepared(1), release(1);
    std::atomic<bool> first{true};
    std::exception_ptr failure;
    auto large = RuntimeAccess::Start(session,
        [&, body = MakePipeline(input, plan, output, true, 1, 8 << 20).invoke](
            QueryState& query, std::size_t index) {
          auto result = InvokeResult::Waiting;
          try { result = body(query, index); }
          catch (...) { failure = std::current_exception(); }
          if (first.exchange(false)) {
            prepared.count_down();
            release.wait();
          }
          if (failure) std::rethrow_exception(failure);
          return result;
        }, {}, [output] { output->Fail(); }, 1);
    prepared.wait();
    auto small = RuntimeAccess::Start(session,
        [](QueryState&, std::size_t) { return InvokeResult::Finished; },
        1 << 20);
    const bool independent_ready = small->WaitFor(std::chrono::milliseconds{500});
    // Always drain the parked producer, including the expected parent failure.
    release.count_down();
    bool values_ok = false;
    {
      std::lock_guard lock(output->mutex);
      if (output->table) {
        values_ok = Values(*output->table) == (std::vector<Cell>{10, 11, 12, 13});
        large->TransferOutput(*output->table);
        output->table.reset();
      }
    }
    large->FinishOutput();
    large->Wait();
    small->Wait();
    runtime->Close();
    CHECK(!failure);
    CHECK(values_ok);
    CHECK(runtime->stats().working_live_bytes == 0);
    CHECK(runtime->stats().active_reserved_bytes == 0);
    CHECK(runtime->stats().imported_logical_bytes == 0);
    CHECK(independent_ready);
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
