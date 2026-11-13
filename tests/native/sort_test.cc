// SPDX-License-Identifier: Apache-2.0
#include "array_fixture.h"
#include "quixote/query.h"
#include "runtime_factory.h"
#include "pipeline.h"
#include <future>
#include <latch>

using namespace quixote;

void SortBatchesAndCompose(std::size_t workers) {
  auto runtime = MakeTestRuntime({workers, 1, 8 << 20});
  Session session(runtime, 4 << 20);
  const Schema schema{{{"key", Type::Int64, true, {}}, {"value", Type::Decimal128(20, 0), true, {}}}, {}};
  auto query = session.FromTable(Table::FromBatches(schema, {
      FixtureBatch(schema, {{2, {}, 1}, {3, 6, 4}}, 3, true),
      FixtureBatch(schema, {{1, 2, {}}, {5, 7, 8}}, 9, true)}))
      .Sort({{"key"}, {"value", true}});
  auto result = query.Collect();
  CHECK(Values(result) == (std::vector<Cell>{1, 1, 2, 2, {}, {}}));
  CHECK(Values(result, 1) == (std::vector<Cell>{5, 4, 7, 3, 8, 6}));
  CHECK(Values(query.Limit(2).Select({Col("value").Sum()}).Collect()) == (std::vector<Cell>{9}));
  CHECK(query.Explain().find("sort [key asc nulls last, value desc nulls last]") != std::string::npos);
  auto stream = query.Stream();
  auto first = stream.Next();
  CHECK(first && first->num_rows() == 6);
  CHECK(!stream.Next());
  CHECK(runtime->stats().active_reserved_bytes == 0);
  CHECK(runtime->stats().working_live_bytes == 0);
}

void CloseSortedStream() {
  const Schema schema{{{"x", Type::Int64, true, {}}}, {}};
  std::vector<Cell> input;
  for (int i = 70000; i > 0; --i) input.push_back(i);
  auto runtime = MakeTestRuntime({1, 1, 16 << 20});
  Session session(runtime, 8 << 20);
  auto stream = session.FromTable(Table::FromBatches(schema, {FixtureBatch(schema, {input})}))
      .Sort({{"x"}}).Stream();
  auto first = stream.Next();
  CHECK(first && first->num_rows() == 32768);
  stream.Close();
  CHECK(runtime->stats().working_live_bytes == 0);
  CHECK(runtime->stats().active_reserved_bytes == 0);
  runtime->Close();
  const auto retained = Values(Table::FromBatches(schema, {*first}));
  CHECK(retained.front() == 1 && retained.back() == 32768);
}

class BlockingSource final : public BatchSource {
 public:
  const Schema& schema() const override { return schema_; }
  std::optional<Batch> Next() override {
    if (!sent_) { sent_ = true; return FixtureBatch(schema_, {{3, 1}}); }
    entered.count_down();
    release.wait();
    throw EngineError(ErrorCode::Cancelled, "source cancelled");
  }
  void RequestCancel() noexcept override { release.count_down(); }
  std::latch entered{1}, release{1};
 private:
  Schema schema_{{{"x", Type::Int64, false, {}}}, {}};
  bool sent_ = false;
};

void CancelAcceptedRead() {
  auto runtime = MakeTestRuntime({1, 1, 8 << 20});
  Session session(runtime, 4 << 20);
  auto source = std::make_shared<BlockingSource>();
  auto query = session.FromSource(source).Sort({{"x"}});
  auto result = std::async(std::launch::async, [&] {
    try { (void)query.Collect(); }
    catch (const EngineError& error) { return error.code() == ErrorCode::Cancelled; }
    return false;
  });
  source->entered.wait();
  session.Cancel();
  CHECK(result.get());
  CHECK(runtime->stats().working_live_bytes == 0);
  CHECK(runtime->stats().active_reserved_bytes == 0);
}

void CollectionHandoffIsFinal() {
  using namespace quixote::detail;
  const Schema schema{{{"x", Type::Int64, false, {}}}, {}};
  auto runtime = MakeTestRuntime({1, 1, 4 << 20});
  Session session(runtime, 1 << 20);
  auto channel = std::make_shared<OutputState>();
  channel->batch = FixtureBatch(schema, {{3, 1}});
  channel->finished = true;
  auto output = std::make_shared<OutputState>();
  auto plan = std::make_shared<BoundPlan>(BindSort(BindInput(schema), {{"x"}}));
  auto invoke = MakeSortPipeline(std::make_shared<Input>(schema, channel), plan, output, true);
  bool sealed = false;
  auto state = RuntimeAccess::Start(session, [&](QueryState& query, std::size_t index) {
    const auto result = invoke(query, index);
    if (!output->table) return result;
    CHECK(Values(*output->table) == (std::vector<Cell>{1, 3}));
    output->table.reset();
    // A wake can race the collector between taking the table and FinishOutput.
    CHECK(invoke(query, index) == InvokeResult::Waiting);
    sealed = !output->table;
    return InvokeResult::Finished;
  });
  state->Wait();
  CHECK(sealed);
}

int main() {
  SortBatchesAndCompose(1);
  SortBatchesAndCompose(4);
  CloseSortedStream();
  CancelAcceptedRead();
  CollectionHandoffIsFinal();
}
