// SPDX-License-Identifier: MIT
#pragma once
#include "array_fixture.h"
#include "runtime_factory.h"
#include "pipeline.h"
#include "query.h"
#include "runtime.h"

// CPU quanta and published batch boundaries are independent contracts.
template <class Factory>
void CheckProjectionInvocationQuantum(Factory factory) {
  using namespace quixote;
  using namespace quixote::detail;
  const Schema schema{{{"x", Type::Int64, false, {}}, {"y", Type::Int64, false, {}}}, {}};
  std::vector<Cell> x(262211), y(x.size());
  for (uint64_t row = 0; row < x.size(); ++row) { x[row] = row; y[row] = row + 1; }
  auto runtime = MakeTestRuntime({1, 1, 64 << 20});
  Session session(runtime, 16 << 20);
  auto input = std::make_shared<Input>(Table::FromBatches(schema,
      {FixtureBatch(schema, {x, y}, 5, true)}));
  auto plan = std::make_shared<BoundPlan>(BindSelect(
      BindFilter(BindInput(schema), Col("x").Less(Lit(int64_t{200000}))),
      {Col("x").Add(Col("y")).Alias("v")}));
  auto output = std::make_shared<OutputState>();
  auto body = factory(std::move(input), plan, output, 1, NewDeleteResource());
  unsigned yields = 0;
  auto pending = RuntimeAccess::Start(session,
      [&, body = std::move(body)](QueryState& query, std::size_t index) {
        const auto status = body(query, index);
        if (status == InvokeResult::Ready) ++yields;
        return status;
      }, {}, [output] { output->Fail(); }, 1);
  std::optional<Table> result;
  {
    std::unique_lock lock(output->mutex);
    output->changed.wait_for(lock, std::chrono::seconds(5),
        [&] { return output->failed || output->table.has_value(); });
    if (output->table) {
      pending->TransferOutput(*output->table);
      result = std::move(output->table);
      output->table.reset();
    }
  }
  if (result) pending->FinishOutput();
  else pending->Cancel();
  pending->Wait();
  CHECK(result);
  // Four complete 64K windows yield; the final 67 rows finish the context.
  CHECK(yields == 4);
  const auto values = Values(*result);
  CHECK(values.size() == 200000);
  for (uint64_t row = 0; row < values.size(); ++row) CHECK(values[row] == Cell(2 * row + 1));
  CHECK(runtime->stats().working_live_bytes == 0);
}
