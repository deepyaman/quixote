// SPDX-License-Identifier: MIT
#include "array_fixture.h"
#include "runtime_factory.h"
#include "quixote/query.h"
#include "quixote/error.h"
#include "query.h"
#include "pipeline.h"
#include "runtime.h"
#include "fused_context.h"
#include "projection_invocations.h"
#include <array>
#include <atomic>
#include <iostream>
#include <latch>
#include <limits>
#include <memory_resource>

class GatedAllocator : public std::pmr::memory_resource {
 public:
  explicit GatedAllocator(bool fail) : fail_(fail) {}
  std::latch entered{1}, release{1};
 private:
  void* do_allocate(std::size_t bytes, std::size_t alignment) override {
    if (first_.exchange(false)) {
      entered.count_down();
      release.wait();
      if (fail_) throw std::bad_alloc();
    }
    return std::pmr::new_delete_resource()->allocate(bytes, alignment);
  }
  void do_deallocate(void* ptr, std::size_t bytes, std::size_t alignment) override {
    std::pmr::new_delete_resource()->deallocate(ptr, bytes, alignment);
  }
  bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override {
    return this == &other;
  }
  std::atomic<bool> first_{true};
  bool fail_;
};

enum class InitializationEnd { Success, AllocationFailure, Cancellation };

void BorrowedInputFitsBudgetAndKeepsOwners(bool same_ledger, bool enough_budget = true) {
  using namespace quixote;
  using namespace quixote::detail;
  const Schema schema{{{"x", Type::Int64, false, {}}, {"y", Type::Int64, false, {}}}, {}};
  auto runtime = MakeTestRuntime({1, 1, 8 << 20});
  // Pointer bindings plus chunk descriptors alone exceed the failing budget.
  Session session(runtime, (enough_budget ? 64 : 16) << 10);
  auto ledger = same_ledger ? RuntimeAccess::Ledger(RuntimeAccess::Bind(session))
                            : std::make_shared<MemoryLedger>();
  auto source_budget = std::make_shared<QueryBudget>(ledger, 1 << 20);
  std::atomic<unsigned> releases{0};
  std::vector<Batch> batches;
  for (int64_t i = 0; i < 512; ++i) {
    auto owner = std::shared_ptr<std::array<int64_t, 2>>(
        new std::array<int64_t, 2>{i, i + 1}, [&](auto* data) { delete data; ++releases; });
    auto values = Buffer::Import(ledger, owner,
        {reinterpret_cast<const std::byte*>(owner->data()), 16});
    const std::array columns{Column{values.Slice(0, 8), {}, 0},
                             Column{values.Slice(8, 8), {}, 0}};
    auto batch = MakeBatch(source_budget, schema, 1, columns);
    ExportBatch(batch);
    batches.push_back(std::move(batch));
  }
  source_budget.reset();
  auto input = std::make_shared<Input>(Table::FromBatches(schema, std::move(batches)));
  auto plan = std::make_shared<BoundPlan>(BindSelect(
      BindFilter(BindInput(schema), Col("x").Equal(Lit(int64_t{255}))),
      {Col("x").Add(Col("y"))}));
  auto output = std::make_shared<OutputState>();
  auto body = MakeFusedProjection(std::move(input), plan, output, 1);
  std::latch entered(1), release(1);
  auto pending = RuntimeAccess::Start(session,
      [&, body = std::move(body)](QueryState& query, std::size_t index) {
        InvokeResult result;
        try { result = body(query, index); }
        catch (...) { entered.count_down(); release.wait(); throw; }
        entered.count_down(); release.wait();
        return result;
      }, {}, [output] { output->Fail(); });
  entered.wait();
  const auto imported = runtime->stats().imported_logical_bytes;
  const auto released_while_running = releases.load();
  std::optional<Table> result;
  {
    std::lock_guard lock(output->mutex);
    if (output->table) {
      pending->TransferOutput(*output->table);
      result = std::move(output->table);
      output->table.reset();
    }
  }
  if (result) pending->FinishOutput();
  release.count_down();
  bool exhausted = false;
  try { pending->Wait(); }
  catch (const EngineError& error) {
    if (error.code() != ErrorCode::ResourceLimit) throw;
    exhausted = true;
  }
  CHECK(result.has_value() == enough_budget);
  CHECK(exhausted != enough_budget);
  CHECK(imported == (enough_budget || same_ledger ? 8192 : 0));
  CHECK(released_while_running == 0 && releases == 512);
  if (result) CHECK(Values(*result) == (std::vector<Cell>{511}));
  result.reset();
  CHECK(runtime->stats().active_reserved_bytes == 0);
  CHECK(runtime->stats().working_live_bytes == 0);
  CHECK(runtime->stats().held_bytes == 0);
  CHECK(runtime->stats().imported_logical_bytes == 0);
}

void InitializationLeavesWorkerAvailable(InitializationEnd end) {
  using namespace quixote;
  using namespace quixote::detail;
  const Schema schema{{{"x", Type::Int64, false, {}}, {"y", Type::Int64, false, {}}}, {}};
  auto runtime = MakeTestRuntime({2, 1, 4 << 20});
  Session session(runtime, 1 << 20);
  auto input = std::make_shared<Input>(Table::FromBatches(schema,
      {FixtureBatch(schema, {{1}, {2}})}));
  auto plan = std::make_shared<BoundPlan>(BindSelect(
      BindFilter(BindInput(schema), Col("x").Less(Lit(int64_t{10}))),
      {Col("x").Add(Col("y"))}));
  auto output = std::make_shared<OutputState>();
  auto allocator = std::make_shared<GatedAllocator>(end == InitializationEnd::AllocationFailure);
  auto body = MakeFusedProjection(input, plan, output, 2, allocator);
  std::latch contexts_entered(2);
  std::atomic<unsigned> calls{0};
  auto pending = RuntimeAccess::Start(session,
      [&, body = std::move(body)](QueryState& query, std::size_t index) {
        if (calls.fetch_add(1) < 2) contexts_entered.count_down();
        return body(query, index);
      }, {}, [output] { output->Fail(); }, 2);
  contexts_entered.wait();
  allocator->entered.wait();
  auto short_query = QueryAccess::StartCollect(session.FromTable(Table::FromBatches(
      schema, {FixtureBatch(schema, {{3, 8}, {0, 0}})})).Select({Col("x").Sum()}));
  const bool short_ready = short_query.WaitFor(std::chrono::seconds(2));
  if (end == InitializationEnd::Cancellation) pending->Cancel();
  allocator->release.count_down();
  const auto short_values = Values(short_query.Finish());
  std::optional<Table> result;
  bool output_ready;
  {
    std::unique_lock lock(output->mutex);
    output_ready = output->changed.wait_for(lock, std::chrono::seconds(2),
        [&] { return output->failed || output->table.has_value(); });
    if (output->table) {
      pending->TransferOutput(*output->table);
      result = std::move(output->table);
      output->table.reset();
    }
  }
  if (output_ready) pending->FinishOutput();
  else pending->Cancel();
  bool allocation_failed = false, cancelled = false;
  try { pending->Wait(); }
  catch (const std::bad_alloc&) { allocation_failed = true; }
  catch (const EngineError& error) {
    if (error.code() != ErrorCode::Cancelled) throw;
    cancelled = true;
  }
  CHECK(short_ready);
  CHECK(short_values == (std::vector<Cell>{11}));
  CHECK(output_ready);
  CHECK(allocation_failed == (end == InitializationEnd::AllocationFailure));
  CHECK(cancelled == (end == InitializationEnd::Cancellation));
  if (end != InitializationEnd::Success) CHECK(!result);
  else CHECK(result && Values(*result) == (std::vector<Cell>{3}));
  result.reset();
  CHECK(runtime->stats().active_reserved_bytes == 0);
  CHECK(runtime->stats().working_live_bytes == 0);
}

void FiniteReductionPublishesWithoutRescheduling() {
  using namespace quixote;
  using namespace quixote::detail;
  const Schema schema{{{"x", Type::Int64, true, {}}}, {}};
  auto runtime = MakeTestRuntime({1, 1, 4 << 20});
  Session session(runtime, 1 << 20);
  auto input = std::make_shared<Input>(Table::FromBatches(schema,
      {FixtureBatch(schema, {{3, {}, 8}}, 3, true)}));
  auto plan = std::make_shared<BoundPlan>(BindSelect(BindInput(schema), {Col("x").Sum()}));
  auto output = std::make_shared<OutputState>();
  std::latch entered(1), release(1);
  int calls = 0;
  auto invocation = MakePipeline(input, plan, output, true, 1, 1 << 20).invoke;
  auto pending = RuntimeAccess::Start(session,
      [&, body = std::move(invocation)](QueryState& query, std::size_t index) {
        const bool first = ++calls == 1;
        InvokeResult result;
        try { result = body(query, index); }
        catch (...) {
          if (first) { entered.count_down(); release.wait(); }
          throw;
        }
        if (first) { entered.count_down(); release.wait(); }
        return result;
      }, {}, [output] { output->Fail(); });
  entered.wait();
  std::optional<Table> snapshot;
  {
    std::lock_guard lock(output->mutex);
    snapshot = output->table;
  }
  pending->Cancel();
  release.count_down();
  bool cancelled = false;
  try { pending->Wait(); }
  catch (const EngineError& error) { cancelled = error.code() == ErrorCode::Cancelled; }
  CHECK(cancelled);
  CHECK(snapshot.has_value());
  CHECK(Values(*snapshot) == (std::vector<Cell>{11}));
  snapshot.reset();
  CHECK(runtime->stats().active_reserved_bytes == 0);
  CHECK(runtime->stats().working_live_bytes == 0);
}

int main() try {
  CheckProjectionInvocationQuantum(quixote::detail::MakeFusedProjection);
  BorrowedInputFitsBudgetAndKeepsOwners(false);
  BorrowedInputFitsBudgetAndKeepsOwners(true);
  BorrowedInputFitsBudgetAndKeepsOwners(false, false);
  InitializationLeavesWorkerAvailable(InitializationEnd::Success);
  InitializationLeavesWorkerAvailable(InitializationEnd::AllocationFailure);
  InitializationLeavesWorkerAvailable(InitializationEnd::Cancellation);
  FiniteReductionPublishesWithoutRescheduling();
  using namespace quixote;
  const Schema schema{{{"x", Type::Int64, false, {}}, {"y", Type::Int64, false, {}}}, {}};
  std::vector<Batch> input;
  int64_t row = 0;
  for (const auto size : {13, 0, 65535, 65553}) {
    std::vector<Cell> x, y;
    for (int i = 0; i < size; ++i, ++row) { x.push_back(row); y.push_back(3 * row + 1); }
    input.push_back(FixtureBatch(schema, {x, y}, 3, true));
  }
  auto runtime = MakeTestRuntime({2, 1, 64 << 20});
  Session session(runtime, 16 << 20);
  {
    using namespace quixote::detail;
    const Schema three{{{"a", Type::Int64, false, {}}, {"p", Type::Int64, false, {}},
                         {"b", Type::Int64, false, {}}}, {}};
    const Schema one{{{"value", Type::Int64, false, {}}}, {}};
    auto a = FixtureBatch(one, {{1, 2, 3}}, 1, true);
    auto p = FixtureBatch(one, {{10, 0, 10}}, 5, true);
    auto b = FixtureBatch(one, {{100, 200, 300}}, 3, true);
    auto ledger = std::make_shared<MemoryLedger>();
    auto budget = std::make_shared<QueryBudget>(ledger, 4096);
    const std::array columns{Columns(a)[0], Columns(p)[0], Columns(b)[0]};
    auto input = Table::FromBatches(three, {MakeBatch(budget, three, 3, columns)});
    CHECK(Values(session.FromTable(input).Filter(Col("p").Equal(Lit(int64_t{10})))
        .Select({Col("b").Add(Col("a"))}).Collect({{}, 4}))
        == (std::vector<Cell>{101, 303}));
  }
  auto table = Table::FromBatches(schema, input);
  auto base = session.FromTable(table);
  const auto values = std::vector<Expr>{Col("x").Add(Col("y")).Alias("value")};
  auto result = base.Filter(Col("x").Less(Lit(int64_t{131091}))).Select(values).Collect({{}, 4});
  CHECK(result.num_rows() == 131091);
  CHECK(result.batches().size() <= 4);
  const auto actual = Values(result);
  for (std::size_t i = 0; i < actual.size(); ++i) CHECK(actual[i] == int64_t(4 * i + 1));
  CHECK(Values(base.Filter(Col("x").Equal(Lit(int64_t{131090}))).Select(values).Collect({{}, 4}))
      == (std::vector<Cell>{524361}));
  CHECK(base.Filter(Col("x").Equal(Lit(int64_t{-1}))).Select(values).Collect({{}, 4}).num_rows() == 0);
  CHECK(session.FromTable(Table::FromBatches(schema, {})).Filter(Col("x").Less(Lit(int64_t{5})))
      .Select(values).Collect().num_rows() == 0);
  auto stream = base.Filter(Col("x").Less(Lit(int64_t{131091}))).Select(values).Stream({{}, 4});
  std::vector<Batch> held;
  while (auto batch = stream.Next()) held.push_back(*batch);
  CHECK(Values(Table::FromBatches(result.schema(), held)) == actual);
  const auto maximum = std::numeric_limits<int64_t>::max();
  const auto minimum = std::numeric_limits<int64_t>::min();
  auto overflow = session.FromTable(Table::FromBatches(schema, {FixtureBatch(schema, {{maximum}, {1}})}))
      .Filter(Col("x").Equal(Lit(maximum))).Select(values).Collect();
  CHECK(Values(overflow) == (std::vector<Cell>{minimum}));
  std::vector<Cell> long_x, long_y;
  for (int64_t i = 0; i < 262211; ++i) { long_x.push_back(i); long_y.push_back(i + 1); }
  auto windows = session.FromTable(Table::FromBatches(schema,
      {FixtureBatch(schema, {long_x, long_y}, 5, true)}))
      .Filter(Col("x").Less(Lit(int64_t{200000}))).Select(values).Collect({{}, 1});
  const auto window_values = Values(windows);
  CHECK(window_values.size() == 200000);
  for (std::size_t i = 0; i < window_values.size(); ++i)
    CHECK(window_values[i] == int64_t(2 * i + 1));
  bool exhausted = false;
  try { (void)base.Filter(Col("x").Less(Lit(int64_t{131091}))).Select(values).Collect({64 << 10, 4}); }
  catch (const EngineError& error) { exhausted = error.code() == ErrorCode::ResourceLimit; }
  CHECK(exhausted);
  for (int i = 0; i < 8; ++i) {
    auto pending = detail::QueryAccess::StartCollect(
        base.Filter(Col("x").Less(Lit(int64_t{131091}))).Select(values), {{}, 4});
    pending.Close();
    CHECK(runtime->stats().active_reserved_bytes == 0);
    CHECK(runtime->stats().working_live_bytes == 0);
  }
  CHECK(runtime->stats().working_live_bytes == 0);
} catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}
