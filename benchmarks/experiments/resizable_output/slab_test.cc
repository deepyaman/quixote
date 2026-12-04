// SPDX-License-Identifier: MIT
#include "array_fixture.h"
#include "runtime_factory.h"
#include "pipeline.h"
#include "query.h"
#include "runtime.h"
#include "quixote/query.h"
#include "../fused_projection/fused_context.h"
#include <iostream>
#include <latch>

void RaggedSlabsStayWithinTheirCapacity() {
  using namespace quixote;
  using namespace quixote::detail;
  const Schema schema{{{"x", Type::Int64, false, {}}, {"y", Type::Int64, false, {}}}, {}};
  std::vector<Batch> batches;
  for (int64_t part = 0; part < 400; ++part) {
    std::vector<Cell> x(1000), y(1000, int64_t{7});
    for (int64_t row = 0; row < 1000; ++row) x[row] = part * 1000 + row;
    batches.push_back(FixtureBatch(schema, {x, y}, part % 7, true));
  }
  auto runtime = MakeTestRuntime({1, 1, 32 << 20});
  Session session(runtime, 5 << 20);
  auto result = session.FromTable(Table::FromBatches(schema, std::move(batches)))
      .Filter(Col("x").Less(Lit(int64_t{400000})))
      .Select({Col("x").Add(Col("y")).Alias("v")}).Collect({{}, 1});
  CHECK(result.batches().size() == 3);
  auto foreign = std::make_shared<MemoryLedger>();
  for (const auto& batch : result.batches()) {
    CHECK(batch.num_rows() > 0 && batch.num_rows() <= 163840);
    CHECK(Columns(batch)[0].values.ForeignOwner(foreign.get()).second == batch.num_rows() * 8);
  }
  const auto values = Values(result);
  CHECK(values.size() == 400000);
  for (uint64_t row = 0; row < values.size(); ++row) CHECK(values[row] == Cell(row + 7));
  CHECK(runtime->stats().working_live_bytes == 0);
}

int main() try {
  using namespace quixote;
  using namespace quixote::detail;
  std::shared_ptr<MemoryLedger> ledger;
  std::optional<Table> held;
  uint64_t during_first_window = 0;
  InvokeResult first_result = InvokeResult::Finished;
  {
    const Schema schema{{{"x", Type::Int64, false, {}}, {"y", Type::Int64, false, {}}}, {}};
    std::vector<Cell> x(262144), y(x.size(), int64_t{7});
    for (uint64_t row = 0; row < x.size(); ++row) x[row] = row;
    auto runtime = MakeTestRuntime({1, 1, 32 << 20});
    Session session(runtime, 8 << 20);
    ledger = RuntimeAccess::Ledger(RuntimeAccess::Bind(session));
    auto input = std::make_shared<Input>(Table::FromBatches(schema,
        {FixtureBatch(schema, {x, y}, 3, true)}));
    auto plan = std::make_shared<BoundPlan>(BindSelect(
        BindFilter(BindInput(schema), Col("x").Less(Lit(int64_t{200000}))),
        {Col("x").Add(Col("y")).Alias("v")}));
    auto output = std::make_shared<OutputState>();
    auto body = MakeFusedProjection(std::move(input), plan, output, 1);
    std::latch first_window(1), resume(1);
    bool first = true;
    auto pending = RuntimeAccess::Start(session,
        [&, body = std::move(body)](QueryState& query, std::size_t index) {
          InvokeResult result;
          try { result = body(query, index); }
          catch (...) {
            if (first) { first = false; first_window.count_down(); resume.wait(); }
            throw;
          }
          if (first) {
            first = false;
            first_result = result;
            first_window.count_down();
            resume.wait();
          }
          return result;
        }, {}, [output] { output->Fail(); }, 1);
    first_window.wait();
    during_first_window = ledger->stats().working_live_bytes;
    resume.count_down();
    bool ready;
    {
      std::unique_lock lock(output->mutex);
      ready = output->changed.wait_for(lock, std::chrono::seconds(5),
          [&] { return output->failed || output->table.has_value(); });
      if (output->table) {
        pending->TransferOutput(*output->table);
        held = std::move(output->table);
        output->table.reset();
      }
    }
    if (held) pending->FinishOutput();
    else pending->Cancel();
    pending->Wait();
    CHECK(ready && held);
    // Fail only after the worker has been released and drained.
    CHECK(first_result == InvokeResult::Ready);
    CHECK(during_first_window >= 2097152 && during_first_window < 2162688);
    CHECK(held->batches().size() == 1);
    CHECK(held->num_rows() == 200000);
    CHECK(ledger->stats().working_live_bytes == 0);
    CHECK(ledger->stats().held_bytes == 1600096);
  }
  CHECK(ledger->stats().active_reserved_bytes == 0);
  const auto values = Values(*held);
  CHECK(values.size() == 200000);
  int64_t sum = 0;
  for (uint64_t row = 0; row < values.size(); ++row) {
    CHECK(values[row] == Cell(row + 7));
    sum += *values[row];
  }
  CHECK(sum == 20001300000);
  held.reset();
  CHECK(ledger->stats().held_bytes == 0);
  CHECK(ledger->stats().metadata_logical_bytes == 0);
  RaggedSlabsStayWithinTheirCapacity();
  std::cout << "slab: charged across yields, ordered, exact export and late release passed\n";
} catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}
