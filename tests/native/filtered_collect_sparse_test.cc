// SPDX-License-Identifier: MIT
#include <iostream>
#include "array_fixture.h"
#include "quixote/query.h"
#include "runtime_factory.h"

using namespace quixote;
using namespace quixote::detail;

int main() try {
  const Schema schema{{{"x", Type::Int64, false, {}}, {"y", Type::Int64, false, {}}}, {}};
  std::vector<Cell> x(32775, 1), y(32775, 10);
  x[0] = -1; x[32767] = -2; x[32774] = -3;
  auto runtime = MakeTestRuntime({1, 1, 4 << 20});
  Session session(runtime, 64 << 10);
  auto query = session.FromTable(Table::FromBatches(schema,
      {FixtureBatch(schema, {x, y}, 7, true)}))
      .Filter(Col("x").Less(Lit(int64_t{0})))
      .Select({Col("x").Add(Col("y"))});
  auto result = query.Collect({.max_contexts = 1});
  runtime->Close();
  CHECK(Values(result) == (std::vector<Cell>{9, 8, 7}));
  const auto stats = runtime->stats();
  CHECK(stats.working_live_bytes == 0 && stats.active_reserved_bytes == 0);
  CHECK(stats.imported_logical_bytes == 0 && stats.held_bytes < (64 << 10));
  std::cout << "sparse output fits a 64 KiB query budget\n";
} catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}
