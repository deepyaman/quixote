// SPDX-License-Identifier: MIT
#include <array>
#include <cstring>
#include <iostream>
#include <optional>
#include "array_fixture.h"
#include "batch.h"
#include "memory.h"
using namespace quixote;
using namespace quixote::detail;
void ImportedAliasesRetainOneAllocation() {
  auto ledger = std::make_shared<MemoryLedger>();
  auto budget = std::make_shared<QueryBudget>(ledger, 1 << 20);
  std::optional<Batch> imported;
  std::weak_ptr<std::array<int64_t, 16>> original;
  {
    auto source_ledger = std::make_shared<MemoryLedger>();
    auto source_budget = std::make_shared<QueryBudget>(source_ledger, 1 << 20);
    auto owner = std::make_shared<std::array<int64_t, 16>>();
    (*owner)[0] = 11;
    (*owner)[8] = 37;
    original = owner;
    auto storage = Buffer::Import(source_ledger, owner,
        {reinterpret_cast<const std::byte*>(owner->data()), 128});
    Schema schema;
    std::vector<Column> columns;
    for (int i = 0; i < 64; ++i) {
      schema.fields.push_back({"c" + std::to_string(i), Type::Int64, false, {}});
      columns.push_back({storage.Slice(i % 2 ? 64 : 0, 64), {}, 0});
    }
    auto source = MakeBatch(source_budget, schema, 4, columns);
    BudgetResource scratch(budget);
    imported.emplace(ImportBatch(budget, &scratch, source));
    ExportBatch(*imported);
    CHECK(ledger->stats().imported_logical_bytes == 128);
  }
  CHECK(!original.expired());
  for (int i = 0; i < 64; ++i) {
    int64_t value;
    std::memcpy(&value, Columns(*imported)[i].values.data(), 8);
    CHECK(value == (i % 2 ? 37 : 11));
  }
  imported.reset();
  CHECK(original.expired());
  budget->Close();
  const auto stats = ledger->stats();
  CHECK(stats.active_reserved_bytes == 0 && stats.working_live_bytes == 0 &&
        stats.held_bytes == 0 && stats.imported_logical_bytes == 0);
}

void ImportedMixedOwners() {
  auto ledger = std::make_shared<MemoryLedger>();
  auto budget = std::make_shared<QueryBudget>(ledger, 1 << 20);
  {
    auto source_ledger = std::make_shared<MemoryLedger>();
    auto source_budget = std::make_shared<QueryBudget>(source_ledger, 1 << 20);
    auto ints = std::make_shared<std::array<int64_t, 16>>();
    (*ints)[0] = 11; (*ints)[1] = 13;
    (*ints)[8] = 37; (*ints)[9] = 41;
    auto bits = std::make_shared<std::array<std::byte, 16>>();
    (*bits)[0] = std::byte{2}; (*bits)[8] = std::byte{3};
    auto values = Buffer::Import(source_ledger, ints,
        {reinterpret_cast<const std::byte*>(ints->data()), 128});
    auto bitmap = Buffer::Import(source_ledger, bits, *bits);
    const std::array<int64_t, 2> local_values{5, 7};
    auto local = Buffer::Copy(budget, std::as_bytes(std::span(local_values)));
    Schema schema{{{"b", Type::Boolean, true, {}}, {"y", Type::Int64, false, {}},
                   {"x", Type::Int64, false, {}}, {"local", Type::Int64, false, {}}}};
    const std::array<Column, 4> columns{{{bitmap.Slice(0, 1), bitmap.Slice(8, 1), 0},
        {values.Slice(64, 16), {}, 0}, {values.Slice(0, 16), {}, 0}, {local, {}, 0}}};
    auto source = MakeBatch(source_budget, schema, 2, columns);
    BudgetResource scratch(budget);
    auto imported = ImportBatch(budget, &scratch, source);
    auto again = ImportBatch(budget, &scratch, imported);
    CHECK(ledger->stats().imported_logical_bytes == 144);
    const auto actual = Columns(again);
    CHECK(actual[0].values.data()[0] == std::byte{2});
    CHECK(actual[0].validity.data()[0] == std::byte{3});
    const std::array<std::array<int64_t, 2>, 3> expected{{{37, 41}, {11, 13}, {5, 7}}};
    for (int i = 1; i < 4; ++i) {
      std::array<int64_t, 2> result;
      std::memcpy(result.data(), actual[i].values.data(), 16);
      CHECK(result == expected[i - 1]);
    }
  }
  budget->Close();
  const auto stats = ledger->stats();
  CHECK(stats.active_reserved_bytes == 0 && stats.working_live_bytes == 0 &&
        stats.held_bytes == 0 && stats.imported_logical_bytes == 0);
}


int main(){try{ImportedAliasesRetainOneAllocation();ImportedMixedOwners();}catch(const std::exception& e){std::cerr<<e.what()<<"\n";return 1;}}
