// SPDX-License-Identifier: Apache-2.0
#include "array_fixture.h"
#include "quixote/query.h"
#include "runtime_factory.h"
#include "pipeline.h"
#include "sort.h"
#include "window.h"
#include <atomic>
#include <future>
#include <latch>
#include <thread>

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
  for (auto limit : {0, 3, 6, 7}) {
    auto top = query.Limit(limit).Collect();
    const auto expected = std::vector<Cell>{5, 4, 7, 3, 8, 6};
    CHECK(Values(top, 1) == std::vector<Cell>(expected.begin(), expected.begin() + std::min(limit, 6)));
  }
  auto stream = query.Stream();
  auto first = stream.Next();
  CHECK(first && first->num_rows() == 6);
  CHECK(!stream.Next());
  CHECK(runtime->stats().active_reserved_bytes == 0);
  CHECK(runtime->stats().working_live_bytes == 0);
}

void TopKSpansOutputBatches() {
  const Schema schema{{{"key", Type::Int64, true, {}}, {"ordinal", Type::Int64, false, {}}}, {}};
  std::vector<Cell> keys, ordinals, expected;
  for (int i = 0; i < 90000; ++i) {
    keys.push_back(i % 3 == 0 ? Cell{} : Cell{i % 3});
    ordinals.push_back(i);
  }
  for (auto key : {Cell{2}, Cell{1}, Cell{}})
    for (size_t i = 0; i < keys.size() && expected.size() < 65537; ++i)
      if (keys[i] == key) expected.push_back(ordinals[i]);
  auto runtime = MakeTestRuntime({4, 1, 32 << 20});
  Session session(runtime, 16 << 20);
  auto query = session.FromTable(Table::FromBatches(schema, {FixtureBatch(schema, {keys, ordinals})}));
  const auto result = query.Sort({{"key", true}}).Limit(expected.size()).Collect();
  CHECK(Values(result, 1) == expected);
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

namespace {
struct EofSubmission {
  std::atomic<bool> reject{false};
};
EofSubmission* eof_submission;
class EofExecutor final : public quixote::detail::Executor {
 public:
  explicit EofExecutor(std::size_t count) : pool_(MakeTestExecutor(count)) {}
  bool Submit(std::function<void()> task) override {
    if (eof_submission->reject.exchange(false)) return false;
    return pool_->Submit(std::move(task));
  }
  std::size_t capacity() const noexcept override { return pool_->capacity(); }
  std::size_t metadata_bytes() const noexcept override { return sizeof(*this) + pool_->metadata_bytes(); }
  bool IsWorker() const noexcept override { return pool_->IsWorker(); }
  void Drain() override { pool_->Drain(); }
  void Close() override { pool_->Close(); }
 private:
  std::unique_ptr<quixote::detail::Executor> pool_;
};
std::unique_ptr<quixote::detail::Executor> MakeEofExecutor(std::size_t count) {
  return std::make_unique<EofExecutor>(count);
}
}  // namespace

void EofWakeCanRunCancellationHook() {
  using namespace quixote::detail;
  EofSubmission submission;
  eof_submission = &submission;
  auto runtime = RuntimeAccess::Make({2, 1, 4 << 20}, MakeEofExecutor);
  Session session(runtime, 1 << 20);
  const Schema schema{{{"x", Type::Int64, false, {}}}, {}};
  auto channel = std::make_shared<OutputState>();
  channel->finished = true;
  auto output = std::make_shared<OutputState>();
  auto plan = std::make_shared<BoundPlan>(BindSort(BindInput(schema), {{"x"}}));
  auto invoke = MakeSortPipeline(std::make_shared<Input>(schema, channel), plan, output, false);
  std::thread::id worker;
  bool eof_hook = false, unlocked = false;
  auto query = RuntimeAccess::Start(RuntimeAccess::Bind(session), [&](QueryState& state, std::size_t index) {
    CHECK(index == 0);
    worker = std::this_thread::get_id();
    submission.reject = true;
    // Empty input reaches EOF without an earlier wake. The EOF wake readies
    // context one; rejected submission runs the real runtime's hook inline.
    InvokeResult result;
    do { result = invoke(state, index); } while (result == InvokeResult::Ready);
    return result;
  }, {}, [&] {
    eof_hook = output->finished && std::this_thread::get_id() == worker;
    std::thread probe([&] {
      std::unique_lock lock(output->mutex, std::try_to_lock);
      unlocked = lock.owns_lock();
    });
    probe.join();
    // Avoid wedging the failing test; Fail() would deadlock if the probe failed.
    if (unlocked) output->Fail();
  }, 2, {}, true);
  bool failed = false;
  try { query->Wait(); }
  catch (const EngineError& error) { failed = error.code() == ErrorCode::Internal; }
  CHECK(failed);
  CHECK(eof_hook);
  CHECK(unlocked);
  invoke = {};
  runtime->Close();
  CHECK(runtime->stats().working_live_bytes == 0 && runtime->stats().active_reserved_bytes == 0);
}

void IndependentQueryRunsDuringSorting(bool cancel = false, std::size_t after_steps = 4) {
  using namespace quixote::detail;
  auto runtime = MakeTestRuntime({1, 1, 64 << 20});
  Session large(runtime, 32 << 20), small(runtime, 1 << 20);
  const Schema schema{{{"x", Type::Int64, false, {}}}, {}};
  std::vector<Cell> values;
  for (int i = 32768; i > 0; --i) values.push_back(i);
  const auto batch = FixtureBatch(schema, {values});
  auto channel = std::make_shared<OutputState>(), output = std::make_shared<OutputState>();
  auto plan = std::make_shared<BoundPlan>(BindSort(BindInput(schema), {{"x"}}));
  auto invoke = MakeSortPipeline(std::make_shared<Input>(schema, channel), plan, output, false);
  std::shared_ptr<QueryState> independent;
  std::size_t supplied = 0, sorting_steps = 0;
  uint64_t delivered = 0;
  bool saw_output = false, ran_before_output = false;
  auto query = RuntimeAccess::Start(large, [&](QueryState& state, std::size_t index) {
    if (supplied < 8) {
      channel->batch = batch;
      channel->finished = ++supplied == 8;
    } else {
      ++sorting_steps;
    }
    const auto result = invoke(state, index);
    if (output->batch) {
      saw_output = true;
      delivered += output->batch->num_rows();
      output->batch.reset();
    }
    // Admit a separate query after EOF, while a bounded sort of eight full
    // batches must still be unfinished. One CPU worker must rotate queries.
    if (sorting_steps == after_steps) {
      independent = RuntimeAccess::Start(small, [&](QueryState&, std::size_t) {
        ran_before_output = !saw_output;
        if (cancel) large.Cancel();
        return InvokeResult::Finished;
      });
    }
    return result;
  });
  bool cancelled = false;
  try { query->Wait(); }
  catch (const EngineError& error) {
    CHECK(cancel && error.code() == ErrorCode::Cancelled);
    cancelled = true;
  }
  CHECK(cancelled == cancel);
  CHECK(independent);
  independent->Wait();
  invoke = {};
  CHECK(delivered == (cancel ? 0 : 8 * 32768));
  CHECK(ran_before_output);
  CHECK(runtime->stats().working_live_bytes == 0 && runtime->stats().active_reserved_bytes == 0);
}

void SortStepsBoundComparisonsAndPreserveRows() {
  using namespace quixote::detail;
  auto ledger = std::make_shared<MemoryLedger>();
  auto budget = std::make_shared<QueryBudget>(ledger, 16 << 20);
  BudgetResource resource(budget);
  {
    RowOrder order(&resource);
    constexpr uint64_t count = 300003;
    order.rows.reserve(count);
    for (uint64_t i = 0; i < count; ++i) order.rows.push_back({0, i});
    const auto key = [](uint64_t row) { return row * 48271 % 1009; };
    std::size_t steps = 0;
    bool done;
    do {
      std::size_t comparisons = 0;
      done = order.Step([&](const SortRow& left, const SortRow& right) {
        ++comparisons;
        const auto a = key(left.row), b = key(right.row);
        return a < b || (a == b && left.row < right.row);
      });
      CHECK(comparisons <= 131072);
      CHECK(++steps < count);
    } while (!done);
    CHECK(steps > 1);
    std::vector<bool> seen(count);
    CHECK(order.rows.size() == count);
    for (std::size_t i = 0; i < order.rows.size(); ++i) {
      const auto row = order.rows[i].row;
      CHECK(row < count && !seen[row]);
      seen[row] = true;
      if (i) {
        const auto previous = order.rows[i - 1].row;
        CHECK(key(previous) < key(row) || (key(previous) == key(row) && previous < row));
      }
    }
  }
  CHECK(ledger->stats().working_live_bytes == 0);
}

void MergeWorkspaceUsesQueryBudget() {
  using namespace quixote::detail;
  auto ledger = std::make_shared<MemoryLedger>();
  auto budget = std::make_shared<QueryBudget>(ledger, 65536);
  BudgetResource resource(budget);
  bool exhausted = false;
  try {
    RowOrder order(&resource);
    order.rows.reserve(3000);
    for (uint64_t i = 0; i < 3000; ++i) order.rows.push_back({0, i});
    while (!order.Step([](const SortRow& a, const SortRow& b) { return a.row > b.row; })) {}
  } catch (const EngineError& error) { exhausted = error.code() == ErrorCode::ResourceLimit; }
  CHECK(exhausted);
  CHECK(ledger->stats().working_live_bytes == 0);
}

void WindowLargeLiteralDefaults() {
  auto runtime = MakeTestRuntime({1, 1, 8 << 20});
  Session session(runtime, 4 << 20);
  const Schema schema{{{"k", Type::Int64}}};
  auto input = session.FromTable(Table::FromBatches(schema, {FixtureBatch(schema, {{1}})}));
  const auto day = Lit(std::chrono::sys_days{std::chrono::days{-2}});
  for (const auto& [type, fallback] : {std::pair{Type::LargeUtf8(), LitUtf8("é")},
                                       std::pair{Type::LargeBinary(), LitBinary(std::string_view("\0x", 2))},
                                       std::pair{Type::Date64(), day}}) {
    auto value = type.is_date() ? Col("k") : type.is_text() ? LitUtf8("") : LitBinary("");
    auto q = input.Select({Col("k"), value.Cast(type).Alias("v")});
    auto w = q.Window({}, {{"k"}}, {Col("v").Lag(1, fallback).Alias("p"),
                                    Col("v").Lead(1, fallback).Alias("n")});
    auto table = w.Collect();
    CHECK(table.schema().fields[2].type == type && table.schema().fields[3].type == type);
    auto expected = type == Type::Date64() ? Lit(int64_t{-172800000}).Cast(type) : fallback;
    auto matches = w.Select({Col("p").Equal(expected).Alias("p"), Col("n").Equal(expected).Alias("n")}).Collect();
    CHECK(Values(matches, 0) == (std::vector<Cell>{1}));
    CHECK(Values(matches, 1) == (std::vector<Cell>{1}));
  }
}

void WindowPeersAcrossBatches() {
  auto runtime = MakeTestRuntime({1, 1, 8 << 20});
  Session session(runtime, 4 << 20);
  const Schema schema{{{"k", Type::Int64, true, {}}}, {}};
  auto query = session.FromTable(Table::FromBatches(schema, {
      FixtureBatch(schema, {{2, 1}}), FixtureBatch(schema, {{1, {}, 2}})}));
  auto result = query.Window({}, {{"k"}}, {Rank().Alias("r"), DenseRank().Alias("d"),
      RowNumber().Alias("n"), CountRows().Alias("count"), Col("k").Lag().Alias("prev")}).Collect();
  CHECK(Values(result, 1) == (std::vector<Cell>{1, 1, 3, 3, 5}));
  CHECK(Values(result, 2) == (std::vector<Cell>{1, 1, 2, 2, 3}));
  CHECK(Values(result, 3) == (std::vector<Cell>{1, 2, 3, 4, 5}));
  CHECK(Values(result, 4) == (std::vector<Cell>{2, 2, 4, 4, 5}));
  CHECK(Values(result, 5) == (std::vector<Cell>{{}, 1, 1, 2, 2}));
}

void ShortQueryRunsDuringWindowReduction(bool ordered) {
  using namespace quixote::detail;
  auto runtime = MakeTestRuntime({1, 1, 16 << 20});
  Session large(runtime, 8 << 20), small(runtime, 1 << 20);
  constexpr size_t rows = 32768;
  const Schema schema{{{"x", Type::Int64, false, {}}}, {}};
  std::vector<Cell> values(rows, 2);
  values.front() = 1;
  auto channel = std::make_shared<OutputState>(), output = std::make_shared<OutputState>();
  channel->batch = FixtureBatch(schema, {values});
  channel->finished = true;
  std::vector<SortKey> order;
  if (ordered) order.push_back({"x"});
  // Supply the same sorted input that the upstream sort would publish.
  auto plan = BindWindow(BindInput(schema), {}, order, {Col("x").Sum().Alias("s")}).upstream;
  auto invoke = MakeWindowPipeline(std::make_shared<Input>(schema, channel), plan, output);
  std::shared_ptr<QueryState> short_query;
  size_t reduction_steps = 0, first_batch_step = 0, delivered = 0;
  bool ran_before_first_batch = false;
  auto query = RuntimeAccess::Start(large, [&](QueryState& state, size_t index) {
    const bool reducing = !channel->batch;
    if (reducing) ++reduction_steps;
    auto result = invoke(state, index);
    if (output->batch) {
      if (!delivered) first_batch_step = reduction_steps;
      const auto& batch = *output->batch;
      const auto sums = Values(Table::FromBatches(batch.schema(), {batch}), 1);
      for (auto sum : sums) {
        CHECK(sum == (ordered && delivered == 0 ? 1 : 2 * rows - 1));
        ++delivered;
      }
      output->batch.reset();
    }
    // Admit work after two post-EOF steps, with a frame needing eight quanta.
    if (reduction_steps == 2) {
      short_query = RuntimeAccess::Start(small, [&](QueryState&, size_t) {
        ran_before_first_batch = delivered == 0;
        return InvokeResult::Finished;
      });
    }
    return result;
  });
  query->Wait();
  CHECK(short_query);
  short_query->Wait();
  CHECK(ran_before_first_batch);
  CHECK(first_batch_step >= rows / 4096);
  CHECK(delivered == rows);
}

int main() {
  ShortQueryRunsDuringWindowReduction(false);
  ShortQueryRunsDuringWindowReduction(true);
  WindowPeersAcrossBatches();
  WindowLargeLiteralDefaults();
  SortBatchesAndCompose(1);
  SortBatchesAndCompose(4);
  TopKSpansOutputBatches();
  CloseSortedStream();
  CancelAcceptedRead();
  CollectionHandoffIsFinal();
  EofWakeCanRunCancellationHook();
  IndependentQueryRunsDuringSorting();
  IndependentQueryRunsDuringSorting(true);
  IndependentQueryRunsDuringSorting(true, 140);
  SortStepsBoundComparisonsAndPreserveRows();
  MergeWorkspaceUsesQueryBudget();
}
