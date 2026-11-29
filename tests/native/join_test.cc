// SPDX-License-Identifier: Apache-2.0
#include <future>
#include <latch>
#include "array_fixture.h"
#include "quixote/error.h"
#include "runtime_factory.h"
#include "quixote/query.h"

using namespace quixote;

namespace {
class BlockingBuild final : public BatchSource {
 public:
  const Schema& schema() const override { return schema_; }
  std::optional<Batch> Next() override {
    entered.set_value();
    release.wait();
    throw EngineError(ErrorCode::IO, "build read stopped");
  }
  void RequestCancel() noexcept override { if (!stopped.exchange(true)) release.count_down(); }
  std::promise<void> entered;
  std::latch release{1};
  std::atomic<bool> stopped{false};
 private:
  const Schema schema_{{{"k", Type::Int64, false, {}}}, {}};
};

void CancelDuringBuild() {
  auto runtime = MakeTestRuntime({1, 1, 8 << 20});
  Session session(runtime, 4 << 20);
  auto source = std::make_shared<BlockingBuild>();
  auto left = session.FromTable(Table::FromBatches(source->schema(),
      {FixtureBatch(source->schema(), {{2}})}));
  auto stream = left.Join(session.FromSource(source), {"k"}, {"k"}).Stream();
  CHECK(source->entered.get_future().wait_for(std::chrono::seconds(2)) == std::future_status::ready);
  session.Cancel();
  bool cancelled = false;
  try { (void)stream.Next(); }
  catch (const EngineError& e) { cancelled = e.code() == ErrorCode::Cancelled; }
  CHECK(cancelled && source->stopped);
  CHECK(runtime->stats().working_live_bytes == 0 && runtime->stats().active_reserved_bytes == 0);
}

void DuplicateChainAcrossBatches() {
  const Schema schema{{{"k", Type::Int64, true, {}}, {"id", Type::Int64, true, {}}}, {}};
  auto runtime = MakeTestRuntime({4, 1, 32 << 20});
  Session session(runtime, 8 << 20);
  std::vector<Cell> keys(12000, 1);
  std::vector<Cell> ids(keys.size());
  for (std::size_t i = 0; i < ids.size(); ++i) ids[i] = i;
  const auto batch = FixtureBatch(schema, {keys, ids});
  auto right = session.FromTable(Table::FromBatches(schema, {batch, batch, batch}));
  auto left = session.FromTable(Table::FromBatches(schema, {FixtureBatch(schema, {{1, {}}, {1, 2}})}));
  auto query = left.Join(right, {"k"}, {"k"}, JoinType::Left);
  {
    auto stream = query.Stream();
    uint32_t pairs = 0;
    while (auto part = stream.Next()) {
      CHECK(part->num_rows() <= 32768);
      auto values = Values(Table::FromBatches(part->schema(), {*part}), 3);
      for (auto value : values) {
        if (pairs == 36000) CHECK(!value);
        else CHECK(value == pairs % 12000);
        ++pairs;
      }
    }
    CHECK(pairs == 36001);
  }
  bool limited = false;
  try { query.Collect({.memory_limit = 256 << 10}); }
  catch (const EngineError& e) { limited = e.code() == ErrorCode::ResourceLimit; }
  CHECK(limited && runtime->stats().working_live_bytes == 0);
  CHECK(runtime->stats().active_reserved_bytes == 0);
  auto empty = right.Limit(0);
  CHECK(left.Join(empty, {"k"}, {"k"}, JoinType::LeftAnti).Collect().num_rows() == 2);
  CHECK(left.Join(empty, {}, {}, JoinType::Cross).Collect().num_rows() == 0);
}
}  // namespace

int main() {
  CancelDuringBuild();
  DuplicateChainAcrossBatches();
  const Schema schema{{{"k", Type::Int64, true, {}}, {"v", Type::Int64, false, {}}}, {}};
  for (std::size_t workers : {1, 4}) {
    auto runtime = MakeTestRuntime({workers, 1, 32 << 20});
    Session session(runtime, 16 << 20);
    auto left = session.FromTable(Table::FromBatches(schema,
        {FixtureBatch(schema, {{1, 2, {}, 1}, {10, 20, 30, 40}}, 3, true)}));
    auto right = session.FromTable(Table::FromBatches(schema,
        {FixtureBatch(schema, {{1, {}, 1}, {10, 12, 11}})}));
    auto join = [&](JoinType type) { return left.Join(right, {"k"}, {"k"}, type); };
    auto inner = join(JoinType::Inner).Sort({{"v"}, {"v_right"}}).Collect();
    CHECK(Values(inner, 3) == (std::vector<Cell>{10, 11, 10, 11}));
    CHECK(Values(inner, 1) == (std::vector<Cell>{10, 10, 40, 40}));
    auto outer = join(JoinType::Left).Sort({{"v"}, {"v_right"}}).Collect();
    CHECK(outer.schema().fields[3].nullable);
    CHECK(Values(outer, 3) == (std::vector<Cell>{10, 11, {}, {}, 10, 11}));
    CHECK(join(JoinType::LeftSemi).schema() == schema);
    CHECK(Values(join(JoinType::LeftAnti).Sort({{"v"}}).Collect(), 1) ==
          (std::vector<Cell>{20, 30}));
    CHECK(left.Join(right, {}, {}, JoinType::Cross).Collect().num_rows() == 12);
    CHECK(left.Join(right, {"k"}, {"k"}, JoinType::LeftSemi,
                    Col("v").Less(Col("v_right"))).Collect().num_rows() == 1);
  }
}
