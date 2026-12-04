// SPDX-License-Identifier: MIT
#include <array>
#include <iostream>
#include "array_fixture.h"
#include "quixote/query.h"
#include "runtime_factory.h"

using namespace quixote;
using namespace quixote::detail;

int main() {
  try {
    const Schema schema{{{"x", Type::Int64, false, {}},
                         {"y", Type::Int64, false, {}}}, {}};
    auto xs = std::vector<Cell>(32769, 5);
    xs.back() = -7;
    auto left = FixtureBatch(Schema{{schema.fields[0]}, {}}, {xs}, 7, true);
    auto right = FixtureBatch(Schema{{schema.fields[1]}, {}}, {std::vector<Cell>(32769, 3)}, 3, true);
    std::array<Column, 2> columns{Columns(left)[0], Columns(right)[0]};
    for (auto& column : columns) column.validity = {};
    auto owner = std::make_shared<QueryBudget>(std::make_shared<MemoryLedger>(), 1 << 20);
    auto table = Table::FromBatches(schema, {MakeBatch(owner, schema, 32769, columns)});
    auto runtime = MakeTestRuntime({1, 1, 8 << 20});
    Session session(runtime);
    auto query = session.FromTable(table).Filter(Col("x").Less(Lit(int64_t{6})))
        .Select({Col("x").Add(Col("y")).Sum()});
    auto result = query.Collect({.memory_limit = 64 << 10, .max_contexts = 1});
    CHECK(Values(result) == (std::vector<Cell>{262140}));
    auto last = session.FromTable(table).Filter(Col("x").Less(Lit(int64_t{0})))
        .Select({Col("x").Add(Col("y")).Sum()})
        .Collect({.memory_limit = 64 << 10, .max_contexts = 1});
    CHECK(Values(last) == (std::vector<Cell>{-4}));
    auto equal = session.FromTable(table).Filter(Col("y").Equal(Lit(int64_t{3})))
        .Select({Col("x").Add(Col("y")).Sum()})
        .Collect({.memory_limit = 64 << 10, .max_contexts = 1});
    CHECK(Values(equal) == (std::vector<Cell>{262140}));
    auto stream = query.Stream({.memory_limit = 64 << 10, .max_contexts = 1});
    auto batch = stream.Next();
    CHECK(batch && !stream.Next());
    auto streamed = Table::FromBatches(stream.schema(), {*batch});
    stream.Close();
    runtime->Close();
    CHECK(Values(result) == (std::vector<Cell>{262140}));
    CHECK(Values(streamed) == (std::vector<Cell>{262140}));
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
