// SPDX-License-Identifier: MIT
#include <quixote/interchange.h>
#include "check.h"
#include "runtime_factory.h"
#include <cstddef>
#include <cstring>
#include <vector>

int main() {
  using namespace quixote;
  ArrowArrayStream result{};
  auto runtime = MakeConsumerRuntime({1, 1, 128 << 20});
  {
    constexpr int64_t rows = 1000123, offset = 7;
    std::vector<std::byte> x(8 * (rows + offset) + 1), y(x.size());
    for (int64_t i = 0; i < rows; ++i) {
      const int64_t value = i < 13 || i % 7 == 0 ? -1 : 1;
      std::memcpy(x.data() + 1 + 8 * (offset + i), &value, 8);
      std::memcpy(y.data() + 1 + 8 * (offset + i), &i, 8);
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
    const void* left_buffers[]{nullptr, x.data() + 1};
    const void* right_buffers[]{nullptr, y.data() + 1};
    const void* root_buffers[]{nullptr};
    ArrowArray left{rows, 0, offset, 2, 0, left_buffers, nullptr, nullptr, release_array, nullptr};
    ArrowArray right{rows, 0, offset, 2, 0, right_buffers, nullptr, nullptr, release_array, nullptr};
    ArrowArray* arrays[]{&left, &right};
    ArrowArray array{rows, 0, 0, 1, 2, root_buffers, arrays, nullptr, release_array, nullptr};
    auto input = ImportArray(&schema, &array);
    Session session(runtime, 64 << 20);
    auto query = session.FromTable(Table::FromBatches(input.schema(), {input}))
        .Filter(Col("x").Less(Lit(int64_t{0})))
        .Select({Col("x").Add(Col("y")).Alias("value")});
    ExportTable(query.Collect({{}, 1}), &result);
    CHECK(runtime->stats().working_live_bytes == 0);
    CHECK(runtime->stats().active_reserved_bytes == 0);
    CHECK(runtime->stats().held_bytes < 142886 * 8 + (64 << 10));
    session.Close();
    runtime->Close();
  }
  ArrowSchema schema{};
  CHECK(result.get_schema(&result, &schema) == 0);
  CHECK(schema.n_children == 1 && std::strcmp(schema.children[0]->name, "value") == 0);
  uint64_t rows = 0, batches = 0;
  for (;;) {
    ArrowArray output{};
    CHECK(result.get_next(&result, &output) == 0);
    if (!output.release) break;
    CHECK(output.n_children == 1 && output.children[0]->null_count == 0);
    CHECK(output.length == (batches == 0 ? 131072 : 11814));
    const auto* column = output.children[0];
    for (int64_t i = 0; i < output.length; ++i) {
      int64_t value;
      std::memcpy(&value, static_cast<const char*>(column->buffers[1]) + (column->offset + i) * 8, 8);
      CHECK(value == (rows < 13 ? static_cast<int64_t>(rows) - 1 :
                     13 + 7 * static_cast<int64_t>(rows - 13)));
      ++rows;
    }
    ++batches;
    output.release(&output);
  }
  CHECK(rows == 142886 && batches == 2);
  schema.release(&schema);
  result.release(&result);
  CHECK(runtime->stats().held_bytes == 0);
}
