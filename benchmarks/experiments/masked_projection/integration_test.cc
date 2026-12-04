// SPDX-License-Identifier: MIT
#include "array_fixture.h"
#include "runtime_factory.h"
#include "quixote/query.h"

int main() {
  using namespace quixote;
  const Schema schema{{{"x", Type::Int64, false, {}}, {"y", Type::Int64, false, {}}}, {}};
  std::vector<Cell> x(32768), y(32768);
  for (unsigned row = 0; row < x.size(); ++row) {
    x[row] = row % 1024; y[row] = 2 * (row % 1024) + 1;
  }
  auto runtime = MakeTestRuntime({1, 1, 4 << 20});
  Session session(runtime, 1 << 20);
  auto query = session.FromTable(Table::FromBatches(schema,
      {FixtureBatch(schema, {x, y}, 3, true)})).Filter(Col("x").Less(Lit(int64_t{512})))
      .Select({Col("x").Add(Col("y")).Alias("value")});
  const auto check = [](const Table& result) {
    CHECK(result.num_rows() == 16384);
    int64_t sum = 0;
    for (const auto& value : Values(result)) { CHECK(value.has_value()); sum += *value; }
    CHECK(sum == 12574720);
  };
  const auto result = query.Collect({200 << 10, 1});
  check(result);
  auto stream = query.Stream({200 << 10, 1});
  std::vector<Batch> held;
  while (auto batch = stream.Next()) held.push_back(std::move(*batch));
  const auto output_schema = stream.schema();
  stream.Close();
  check(Table::FromBatches(output_schema, std::move(held)));
  CHECK(runtime->stats().working_live_bytes == 0);
}
