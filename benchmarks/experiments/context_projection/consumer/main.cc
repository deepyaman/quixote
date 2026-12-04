// SPDX-License-Identifier: MIT
#include <quixote/interchange.h>
#include "check.h"
#include "runtime_factory.h"
#include <array>
#include <cstring>

int main() {
  using namespace quixote;
  std::array<int64_t, 32768> x{}, y{};
  for (unsigned row = 0; row < x.size(); ++row) {
    x[row] = row % 1024;
    y[row] = 2 * x[row] + 1;
  }
  const auto release_schema = [](ArrowSchema* schema) {
    for (int64_t i = 0; i < schema->n_children; ++i)
      if (schema->children[i]->release) schema->children[i]->release(schema->children[i]);
    schema->release = nullptr;
  };
  const auto release_array = [](ArrowArray* array) {
    for (int64_t i = 0; i < array->n_children; ++i)
      if (array->children[i]->release) array->children[i]->release(array->children[i]);
    array->release = nullptr;
  };
  ArrowSchema left_schema{"l", "x", nullptr, 0, 0, nullptr, nullptr, release_schema, nullptr};
  ArrowSchema right_schema{"l", "y", nullptr, 0, 0, nullptr, nullptr, release_schema, nullptr};
  ArrowSchema* children[]{&left_schema, &right_schema};
  ArrowSchema schema{"+s", "", nullptr, 0, 2, children, nullptr, release_schema, nullptr};
  const void* left_buffers[]{nullptr, x.data()};
  const void* right_buffers[]{nullptr, y.data()};
  const void* root_buffers[]{nullptr};
  ArrowArray left{32768, 0, 0, 2, 0, left_buffers, nullptr, nullptr, release_array, nullptr};
  ArrowArray right{32768, 0, 0, 2, 0, right_buffers, nullptr, nullptr, release_array, nullptr};
  ArrowArray* arrays[]{&left, &right};
  ArrowArray array{32768, 0, 0, 1, 2, root_buffers, arrays, nullptr, release_array, nullptr};
  ArrowArrayStream collected{}, streamed{};
  {
    auto input = ImportArray(&schema, &array);
    auto runtime = MakeConsumerRuntime({1, 1, 4 << 20});
    Session session(runtime, 1 << 20);
    auto query = session.FromTable(Table::FromBatches(input.schema(), {input}))
        .Filter(Col("x").Less(Lit(int64_t{512})))
        .Select({Col("x").Add(Col("y")).Alias("value")});
    ExportTable(query.Collect({200 << 10, 1}), &collected);
    auto cursor = query.Stream({200 << 10, 1});
    std::vector<Batch> held;
    while (auto batch = cursor.Next()) held.push_back(std::move(*batch));
    const auto output_schema = cursor.schema();
    cursor.Close();
    ExportTable(Table::FromBatches(output_schema, std::move(held)), &streamed);
    CHECK(runtime->stats().working_live_bytes == 0);
    CHECK(runtime->stats().active_reserved_bytes == 0);
    session.Close();
    runtime->Close();
  }
  for (auto* stream : {&collected, &streamed}) {
    ArrowSchema output_schema{};
    CHECK(stream->get_schema(stream, &output_schema) == 0);
    CHECK(std::strcmp(output_schema.children[0]->name, "value") == 0);
    uint64_t rows = 0;
    int64_t total = 0;
    for (;;) {
      ArrowArray output{};
      CHECK(stream->get_next(stream, &output) == 0);
      if (!output.release) break;
      CHECK(output.n_children == 1 && output.children[0]->null_count == 0);
      const auto* column = output.children[0];
      for (int64_t row = 0; row < output.length; ++row) {
        int64_t value;
        std::memcpy(&value, static_cast<const char*>(column->buffers[1]) + (column->offset + row) * 8, 8);
        CHECK(value == 3 * static_cast<int64_t>(rows % 512) + 1);
        ++rows;
        total += value;
      }
      output.release(&output);
    }
    CHECK(rows == 16384 && total == 12574720);
    output_schema.release(&output_schema);
    stream->release(stream);
  }
}
