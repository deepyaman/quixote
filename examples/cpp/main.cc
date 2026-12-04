// SPDX-License-Identifier: MIT
#include <quixote/interchange.h>
#include <cstdint>
#include <cstring>
#include <iostream>

struct ExportedBatch {
  ArrowSchema schema{};
  ArrowArray array{};
  ~ExportedBatch() {
    if (array.release) array.release(&array);
    if (schema.release) schema.release(&schema);
  }
};

int main() {
  using namespace quixote;
  const int64_t values[]{1, 2, 0, 600, 3};
  const uint8_t valid = 0b11011;
  const void* buffers[]{&valid, values};
  ArrowSchema schema{"l", "x", nullptr, ARROW_FLAG_NULLABLE, 0, nullptr, nullptr,
    [](ArrowSchema* p) noexcept { p->release = nullptr; }, nullptr};
  ArrowArray array{5, 1, 0, 2, 0, buffers, nullptr, nullptr,
    [](ArrowArray* p) noexcept { p->release = nullptr; }, nullptr};
  auto input = ImportArray(&schema, &array);
  auto runtime = Runtime::Make({2, 1, 4 * 1024 * 1024});
  Session session(runtime, 1024 * 1024);
  auto result = session.FromTable(Table::FromBatches(input.schema(), {input}))
      .Filter(Col("x").Less(Lit(int64_t{512})))
      .Select({Col("x").Add(Lit(int64_t{10})).Alias("value")})
      .Select({Col("value").Sum().Alias("total"), CountRows().Alias("rows")})
      .Collect();
  ExportedBatch output;
  ExportArray(result.batches().front(), &output.schema, &output.array);
  session.Close();
  runtime->Close();
  int64_t total, rows;
  const auto* totals = output.array.children[0];
  const auto* counts = output.array.children[1];
  std::memcpy(&total, static_cast<const char*>(totals->buffers[1]) + totals->offset * 8, sizeof(total));
  std::memcpy(&rows, static_cast<const char*>(counts->buffers[1]) + counts->offset * 8, sizeof(rows));
  if (total != 36 || rows != 3) return 1;
  std::cout << "total=" << total << " rows=" << rows << '\n';
}
