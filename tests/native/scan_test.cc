// SPDX-License-Identifier: Apache-2.0
#include <atomic>
#include <algorithm>
#include <array>
#include <latch>
#include "array_fixture.h"
#include "check.h"
#include "pipeline.h"
#include "query.h"
#include "quixote/error.h"
#include "runtime_factory.h"
#include "scan.h"

using namespace quixote;
using namespace quixote::detail;
using namespace std::chrono_literals;

Batch Compact(const std::shared_ptr<QueryBudget>& budget, const Batch& input,
              std::span<const uint32_t> selection) {
  auto column = GatherColumn(budget, input.schema().fields[0], Columns(input)[0], selection);
  return MakeBatch(budget, input.schema(), selection.size(), {&column, 1});
}

struct DelayedScan : ScanPlan {
  Schema fields{{{"x", Type::Int64, false, {}}}, {}};
  mutable std::latch reading{1}, release{1}, later{1}, later_finished{1};
  mutable std::atomic<int> finished_reads{0};
  const Schema& schema() const override { return fields; }
  struct State : ScanState {
    const DelayedScan& plan;
    std::shared_ptr<QueryBudget> budget;
    std::array<int, 2> steps{};
    std::array<std::optional<Batch>, 2> filters, output;
    State(const DelayedScan& plan, std::shared_ptr<QueryBudget> budget)
        : plan(plan), budget(std::move(budget)) {}
    std::optional<std::span<const Column>> BorrowOutput(std::size_t, uint32_t) override { return {}; }
    ScanOutput Hydrate(std::size_t context, uint32_t,
                       std::span<const uint32_t> selection) override {
      output[context] = Compact(budget, *filters[context], selection);
      return {Columns(*output[context]), true};
    }
    ScanResult Next(QueryState& query, std::size_t context, uint64_t max_rows, ScanWork&) override {
      switch (steps[context]++) {
        case 0:
          query.StartIO(context, [this, context] {
            if (context == 0) { plan.reading.count_down(); plan.release.wait(); }
            ++plan.finished_reads;
          });
          return {ScanStatus::Waiting, {}, 0};
        case 1:
        case 2: {
          const auto part = 2 * context + steps[context] - 2;
          const uint64_t offsets[] = {0, 3, 4, 6};
          const uint64_t counts[] = {3, 1, 2, 1};
          const uint64_t ordinal = offsets[part], rows = counts[part];
          CHECK(rows <= max_rows);
          auto data = MutableBuffer::Allocate(budget, rows * sizeof(int64_t));
          for (uint64_t r = 0; r < rows; ++r) {
            const int64_t value = 10 + ordinal + r;
            std::memcpy(data.data() + r * sizeof(value), &value, sizeof(value));
          }
          Column column{std::move(data).Freeze(), {}, 0};
          filters[context] = MakeBatch(budget, plan.fields, rows, {&column, 1});
          if (context == 1 && part == 2) plan.later.count_down();
          return {ScanStatus::Ready, Columns(*filters[context]), rows, ordinal};
        }
        default:
          if (context == 1) plan.later_finished.count_down();
          return {ScanStatus::Finished, {}, 0};
      }
    }
  };
  std::unique_ptr<ScanState> Open(std::shared_ptr<QueryBudget> budget,
      const ScanProjection& projection, std::size_t contexts, std::span<const ScanKeyFilter>) const override {
    CHECK(contexts == 2 && projection.outputs == std::vector<std::size_t>{0});
    return std::make_unique<State>(*this, std::move(budget));
  }
};

// Small, uneven pages exercise the real pipeline and scheduler independently of
// a file's encoding. The latch lets another query queue while one slice runs.
struct SmallPageScan : ScanPlan {
  Schema fields{{{"x", Type::Int64, false, {}}}, {}};
  mutable std::latch entered{1}, release{1};
  mutable std::atomic<uint64_t> rows{0};
  const Schema& schema() const override { return fields; }
  struct State : ScanState {
    const SmallPageScan& plan;
    std::optional<std::span<const Column>> BorrowOutput(std::size_t, uint32_t) override { return {}; }
    std::shared_ptr<QueryBudget> budget;
    std::optional<Batch> filters, output;
    State(const SmallPageScan& plan, std::shared_ptr<QueryBudget> budget)
        : plan(plan), budget(std::move(budget)) {}
    ScanOutput Hydrate(std::size_t, uint32_t,
                       std::span<const uint32_t> selection) override {
      output = Compact(budget, *filters, selection);
      return {Columns(*output), true};
    }
    ScanResult Next(QueryState&, std::size_t, uint64_t max_rows, ScanWork&) override {
      const uint64_t begin = plan.rows;
      if (begin == 98321) return {ScanStatus::Finished, {}, 0};
      if (!begin) { plan.entered.count_down(); plan.release.wait(); }
      const uint64_t count = std::min<uint64_t>({max_rows, 1000, 98321 - begin});
      auto data = MutableBuffer::Allocate(budget, count * sizeof(int64_t));
      for (uint64_t r = 0; r < count; ++r) {
        const int64_t value = begin + r;
        std::memcpy(data.data() + r * sizeof(value), &value, sizeof(value));
      }
      Column column{std::move(data).Freeze(), {}, 0};
      plan.rows += count;
      filters = MakeBatch(budget, plan.fields, count, {&column, 1});
      return {ScanStatus::Ready, Columns(*filters), count, begin};
    }
  };
  std::unique_ptr<ScanState> Open(std::shared_ptr<QueryBudget> budget,
      const ScanProjection& projection, std::size_t contexts, std::span<const ScanKeyFilter>) const override {
    CHECK(contexts == 1 && projection.outputs == std::vector<std::size_t>{0});
    return std::make_unique<State>(*this, std::move(budget));
  }
};

Executor* observed_cpu = nullptr;
std::unique_ptr<Executor> ObserveCpu(std::size_t count) {
  auto executor = MakeTestExecutor(count);
  observed_cpu = executor.get();
  return executor;
}

void GroupedBackpressureQuiesces() {
  auto runtime = RuntimeAccess::Make({1, 1, 32 << 20}, ObserveCpu);
  Session session(runtime, 24 << 20);
  auto source = std::make_shared<SmallPageScan>();
  source->release.count_down();
  auto plan = std::make_shared<BoundPlan>(BindGroupBy(BindInput(source->schema()), {Col("x")}, {CountRows()}));
  auto output = std::make_shared<OutputState>();
  auto body = MakePipeline(std::make_shared<Input>(source), plan, output, false, 1, 24 << 20).invoke;
  std::atomic<int> calls{0};
  auto query = RuntimeAccess::Start(session, [&, body = std::move(body)](QueryState& state, std::size_t index) {
    // Turn a runaway rescheduling bug into a finite test failure.
    if (++calls > 100) throw std::runtime_error("grouped output did not quiesce");
    return body(state, index);
  }, {}, [output] { output->Fail(); });
  observed_cpu->Drain();
  const auto settled_calls = calls.load();
  bool ready;
  { std::lock_guard lock(output->mutex); ready = !output->failed && output->batch.has_value(); }
  query->Cancel();
  try { query->Wait(); } catch (const std::exception&) {}
  if (!ready || settled_calls >= 20)
    throw std::runtime_error("grouped scan did not settle with queued output; invocations=" + std::to_string(settled_calls));
  CHECK(runtime->stats().working_live_bytes == 0 && runtime->stats().active_reserved_bytes == 0);
}

void SmallPages() {
  auto runtime = MakeTestRuntime({1, 1, 16 << 20});
  Session session(runtime, 4 << 20);
  auto source = std::make_shared<SmallPageScan>();
  auto query = QueryAccess::Make(session, std::make_shared<Input>(source));
  auto stream = query.Select({Col("x").Sum()}).Stream({{}, 1});
  source->entered.wait();
  auto short_query = RuntimeAccess::Start(session, [source](QueryState&, std::size_t) {
    // Several pages run together, but yield at the row budget even though the
    // page size does not divide it. The short query must precede the next slice.
    CHECK(source->rows == 32768);
    return InvokeResult::Finished;
  });
  source->release.count_down();
  short_query->Wait();
  auto result = stream.Next();
  CHECK(result && Values(Table::FromBatches(stream.schema(), {*result})) ==
        (std::vector<Cell>{4833460360}));
  CHECK(!stream.Next());

  // Collect and pull streaming preserve all rows across quantum boundaries.
  for (const bool collect : {true, false}) {
    auto projected_source = std::make_shared<SmallPageScan>();
    projected_source->release.count_down();
    auto projected = QueryAccess::Make(session, std::make_shared<Input>(projected_source));
    std::vector<Batch> batches;
    if (collect) {
      auto table = projected.Collect({{}, 1});
      batches.assign(table.batches().begin(), table.batches().end());
    } else {
      auto output = projected.Stream({{}, 1});
      while (auto batch = output.Next()) batches.push_back(std::move(*batch));
    }
    const auto values = Values(Table::FromBatches(projected_source->schema(), batches));
    CHECK(values.size() == 98321);
    for (std::size_t i = 0; i < values.size(); ++i) CHECK(values[i] == int64_t(i));
  }

  auto cancelled_source = std::make_shared<SmallPageScan>();
  auto cancelled = QueryAccess::Make(session, std::make_shared<Input>(cancelled_source))
      .Select({Col("x").Sum()}).Stream({{}, 1});
  cancelled_source->entered.wait();
  session.Cancel();
  cancelled_source->release.count_down();
  bool caught = false;
  try { (void)cancelled.Next(); }
  catch (const EngineError& error) { caught = error.code() == ErrorCode::Cancelled; }
  CHECK(caught && cancelled_source->rows == 1000);
}

int main() {
  GroupedBackpressureQuiesces();
  SmallPages();
  auto runtime = MakeTestRuntime({1, 2, 4 << 20});
  Session session(runtime, 1 << 20);
  auto source = std::make_shared<DelayedScan>();
  auto query = QueryAccess::Make(session, std::make_shared<Input>(source));
  auto stream = query.Stream({{}, 2});
  source->reading.wait(); source->later.wait();
  CHECK(!stream.WaitFor(0ms));
  const Schema schema{{{"x", Type::Int64, false, {}}}, {}};
  auto short_result = session.FromTable(Table::FromBatches(schema,
      {FixtureBatch(schema, {{7}})})).Collect();
  CHECK(Values(short_result) == (std::vector<Cell>{7}));
  source->release.count_down();
  std::vector<Batch> batches;
  while (auto batch = stream.Next()) batches.push_back(*batch);
  CHECK(Values(Table::FromBatches(schema, batches)) == (std::vector<Cell>{10, 11, 12, 13, 14, 15, 16}));
  CHECK(source->finished_reads == 2);
  CHECK(runtime->stats().working_live_bytes == 0);
  CHECK(runtime->stats().active_reserved_bytes == 0);
  // One context finishes while its peer waits for I/O. The aggregate must
  // wake the dormant context and settle after the final input completes.
  auto aggregate_source = std::make_shared<DelayedScan>();
  auto aggregate = QueryAccess::Make(session, std::make_shared<Input>(aggregate_source))
      .Select({Col("x").Sum()}).Stream({{}, 2});
  aggregate_source->reading.wait();
  aggregate_source->later_finished.wait();
  CHECK(!aggregate.WaitFor(0ms));
  aggregate_source->release.count_down();
  auto sum = aggregate.Next();
  CHECK(sum && Values(Table::FromBatches(aggregate.schema(), {*sum})) ==
        (std::vector<Cell>{91}));
  CHECK(!aggregate.Next());
  CHECK(aggregate_source->finished_reads == 2);
  CHECK(runtime->stats().working_live_bytes == 0);
  CHECK(runtime->stats().active_reserved_bytes == 0);
  for (const auto limit : {13, 10}) {
    auto filtered_source = std::make_shared<DelayedScan>();
    filtered_source->release.count_down();
    auto filtered = QueryAccess::Make(session, std::make_shared<Input>(filtered_source))
        .Filter(Col("x").Less(Lit(int64_t{limit}))).Collect({{}, 2});
    CHECK(Values(filtered) == (limit == 13 ? std::vector<Cell>{10, 11, 12} : std::vector<Cell>{}));
  }
}
