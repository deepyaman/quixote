// SPDX-License-Identifier: MIT
#include <chrono>
#include <iostream>
#include <latch>
#include "array_fixture.h"
#include "pipeline.h"
#include "query.h"
#include "runtime.h"
#include "runtime_factory.h"

using namespace quixote;
using namespace quixote::detail;
using namespace std::chrono_literals;

int main() try {
  auto runtime = MakeTestRuntime({2, 1, 64ULL << 20});
  Session long_session(runtime, 32ULL << 20), short_session(runtime, 48ULL << 20);
  const Schema schema{{{"x", Type::Int64, true, {}}}, {}};
  std::vector<Cell> values(65537, 7);
  values[32768] = {};
  values.back() = 9;
  auto input = std::make_shared<Input>(Table::FromBatches(schema,
      {FixtureBatch(schema, {values}, 7, true)}));
  auto plan = std::make_shared<BoundPlan>(BindSelect(BindInput(schema),
      {Col("x").Add(Lit(int64_t{1}))}));
  auto output = std::make_shared<OutputState>();
  std::latch entered(1), release(1);
  bool first = true, first_failed = false;
  auto long_query = RuntimeAccess::Start(long_session,
      [&, body = MakePipeline(input, plan, output, true, 1, 32 << 20).invoke](QueryState& query, std::size_t index) {
        const bool gate = first;
        first = false;
        InvokeResult result;
        try { result = body(query, index); }
        catch (...) {
          if (gate) { first_failed = true; entered.count_down(); release.wait(); }
          throw;
        }
        if (gate) { entered.count_down(); release.wait(); }
        return result;
      }, {}, [output] { output->Fail(); }, 1);
  entered.wait();
  bool long_published;
  {
    std::lock_guard lock(output->mutex);
    long_published = output->table.has_value();
  }
  auto short_query = short_session.FromTable(Table::FromBatches(schema,
      {FixtureBatch(schema, {{5}})})).Select({Col("x").Sum()});
  auto pending = QueryAccess::StartCollect(short_query, {{}, 1});
  const bool independent_ready = pending.WaitFor(250ms);
  const auto during = runtime->stats();

  // Drain before asserting, including on the intended baseline failure.
  release.count_down();
  std::optional<Table> long_result;
  {
    std::unique_lock lock(output->mutex);
    output->changed.wait(lock, [&] { return output->failed || output->table.has_value(); });
    if (!output->failed) {
      long_query->TransferOutput(*output->table);
      long_result = std::move(output->table);
      output->table.reset();
    }
  }
  long_query->FinishOutput();
  long_query->Wait();
  auto short_result = pending.Finish();
  CHECK(long_result && long_result->num_rows() == 65537);
  const auto actual = Values(*long_result);
  CHECK(actual.size() == 65537);
  for (std::size_t row = 0; row < actual.size(); ++row)
    CHECK(actual[row] == (row == 32768 ? Cell{} : row == 65536 ? Cell{10} : Cell{8}));
  CHECK(Values(short_result) == (std::vector<Cell>{5}));
  runtime->Close();
  const auto final = runtime->stats();
  CHECK(final.working_live_bytes == 0 && final.active_reserved_bytes == 0);
  CHECK(!first_failed && !long_published && during.held_bytes == 0);
  std::cout << "independent=" << independent_ready
            << " reserved=" << during.active_reserved_bytes
            << " working=" << during.working_live_bytes << '\n';
  CHECK(independent_ready);
} catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}
