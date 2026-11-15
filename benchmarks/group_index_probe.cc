// SPDX-License-Identifier: Apache-2.0
#include "quixote/interchange.h"
#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <map>
#include <optional>
#include <stdexcept>
#include <sys/resource.h>

using namespace quixote;
using Key = std::pair<std::optional<int64_t>, std::optional<int64_t>>;
using Counts = std::map<Key, uint64_t>;
using Clock = std::chrono::steady_clock;

void Require(bool value) {
  if (!value) throw std::runtime_error("grouped result differs from ordered-map oracle");
}
uint64_t Number(const char* text) {
  uint64_t value;
  const auto end = text + std::strlen(text);
  const auto parsed = std::from_chars(text, end, value);
  if (parsed.ec != std::errc{} || parsed.ptr != end || !value)
    throw std::invalid_argument("expected a positive integer");
  return value;
}
double Cpu() {
  rusage usage{};
  if (getrusage(RUSAGE_SELF, &usage)) throw std::runtime_error("getrusage failed");
  return usage.ru_utime.tv_sec + usage.ru_stime.tv_sec +
      (usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) / 1e6;
}

Batch Input(uint64_t begin, uint64_t count, uint64_t cardinality,
            const std::string& shape, Counts& expected) {
  struct Storage {
    std::array<std::vector<int64_t>, 3> values;
    std::array<std::vector<uint8_t>, 2> validity;
    const void* buffers[3][2]{};
    const void* root_buffers[1]{nullptr};
    ArrowArray arrays[3]{};
    ArrowArray* children[3]{&arrays[0], &arrays[1], &arrays[2]};
  };
  auto owner = std::make_unique<Storage>();
  for (auto& values : owner->values) values.resize(count);
  for (auto& validity : owner->validity) validity.resize((count + 7) / 8);
  const bool tuple = shape == "tuple" || shape == "nullable-tuple";
  const bool nullable = shape == "nulls" || shape == "nullable-tuple";
  for (uint64_t row = 0; row < count; ++row) {
    const auto r = begin + row;
    const auto x = int64_t(shape == "skew" && r % 10 ? 0 : r % cardinality);
    const auto y = int64_t((r / cardinality) % 4);
    const bool vx = !nullable || r % 11, vy = !nullable || r % 7;
    owner->values[0][row] = x;
    owner->values[1][row] = y;
    owner->values[2][row] = 1;
    if (vx) owner->validity[0][row / 8] |= uint8_t(1u << (row % 8));
    if (vy) owner->validity[1][row / 8] |= uint8_t(1u << (row % 8));
    ++expected[{vx ? std::optional<int64_t>(x) : std::nullopt,
                tuple && vy ? std::optional<int64_t>(y) : std::nullopt}];
  }
  ArrowSchema fields[3]{};
  ArrowSchema* children[3]{&fields[0], &fields[1], &fields[2]};
  const char* names[3]{"x", "y", "v"};
  for (unsigned c = 0; c < 3; ++c) {
    const bool nulls = nullable && c < 2;
    fields[c] = {"l", names[c], nullptr, nulls ? ARROW_FLAG_NULLABLE : 0,
      0, nullptr, nullptr, [](ArrowSchema* p) { p->release = nullptr; }, nullptr};
    owner->buffers[c][0] = nulls ? owner->validity[c].data() : nullptr;
    owner->buffers[c][1] = owner->values[c].data();
    owner->arrays[c] = {int64_t(count), nulls ? -1 : 0, 0, 2, 0,
      owner->buffers[c], nullptr, nullptr, [](ArrowArray* p) { p->release = nullptr; }, nullptr};
  }
  ArrowSchema schema{"+s", "", nullptr, 0, 3, children, nullptr,
    [](ArrowSchema* p) {
      for (int64_t c = 0; c < p->n_children; ++c) p->children[c]->release(p->children[c]);
      p->release = nullptr;
    }, nullptr};
  ArrowArray array{int64_t(count), 0, 0, 1, 3, owner->root_buffers,
    owner->children, nullptr, [](ArrowArray* p) {
      delete static_cast<Storage*>(p->private_data);
      p->release = nullptr;
    }, owner.get()};
  // ImportArray leaves ownership with the caller on failure.
  auto batch = ImportArray(&schema, &array);
  owner.release();
  return batch;
}

std::optional<int64_t> Read(const ArrowArray& column, uint64_t row) {
  const auto i = column.offset + row;
  if (column.buffers[0] && !(static_cast<const uint8_t*>(column.buffers[0])[i / 8] & (1u << (i % 8))))
    return {};
  int64_t value;
  std::memcpy(&value, static_cast<const uint8_t*>(column.buffers[1]) + i * 8, 8);
  return value;
}
void Validate(const Table& table, const Counts& expected, bool tuple) {
  Require(table.num_rows() == expected.size());
  auto remaining = expected;
  for (const auto& batch : table.batches()) {
    ArrowSchema schema{};
    ArrowArray array{};
    ExportArray(batch, &schema, &array);
    // Release the exported owners even if validation fails.
    struct Release {
      ArrowSchema& schema; ArrowArray& array;
      ~Release() { schema.release(&schema); array.release(&array); }
    } release{schema, array};
    for (uint64_t row = 0; row < batch.num_rows(); ++row) {
      const Key key{Read(*array.children[0], row), tuple ? Read(*array.children[1], row) : std::nullopt};
      const auto it = remaining.find(key);
      Require(it != remaining.end());
      const auto aggregate = tuple ? 2 : 1;
      Require(Read(*array.children[aggregate], row) == int64_t(it->second));
      Require(Read(*array.children[aggregate + 1], row) == int64_t(it->second));
      remaining.erase(it);
    }
  }
  Require(remaining.empty());
}

int main(int argc, char** argv) {
  try {
    if (argc != 6) throw std::invalid_argument("expected ROWS CARDINALITY WORKERS ITERATIONS SHAPE");
    const auto rows = Number(argv[1]), cardinality = Number(argv[2]), workers = Number(argv[3]),
               iterations = Number(argv[4]);
    const std::string shape(argv[5]);
    if (rows > (1 << 24) || cardinality > rows || workers > 64 || iterations > 10000 ||
        (shape != "uniform" && shape != "skew" && shape != "nulls" &&
         shape != "tuple" && shape != "nullable-tuple"))
      throw std::invalid_argument("invalid group probe arguments");
    Counts expected;
    std::vector<Batch> batches;
    for (uint64_t begin = 0; begin < rows; begin += 32768)
      batches.push_back(Input(begin, std::min<uint64_t>(32768, rows - begin), cardinality, shape, expected));
    const auto schema = batches.front().schema();
    auto runtime = Runtime::Make({std::size_t(workers), 1, 1 << 30});
    Session session(runtime, 512 << 20);
    const bool tuple = shape == "tuple" || shape == "nullable-tuple";
    auto query = session.FromTable(Table::FromBatches(schema, std::move(batches))).GroupBy(
      tuple ? std::vector<Expr>{Col("x"), Col("y")} : std::vector<Expr>{Col("x")},
      {Col("v").Sum().Alias("sum"), CountRows().Alias("count")});
    Validate(query.Collect({.max_contexts = std::size_t(workers)}), expected, tuple);
    double wall = 0, cpu = 0;
    for (uint64_t iteration = 0; iteration < iterations; ++iteration) {
      {
        const auto start = Clock::now();
        const auto cpu_start = Cpu();
        auto result = query.Collect({.max_contexts = std::size_t(workers)});
        cpu += Cpu() - cpu_start;
        wall += std::chrono::duration<double>(Clock::now() - start).count();
        Validate(result, expected, tuple);
      }
      Require(runtime->stats().working_live_bytes == 0 && runtime->stats().active_reserved_bytes == 0);
    }
    std::cout << std::setprecision(17) << "{\"long_elapsed_s\":" << wall
      << ",\"cpu_s\":" << cpu << ",\"completed_queries\":" << iterations
      << ",\"result_rows\":" << expected.size() << ",\"working_bytes\":" << runtime->stats().working_live_bytes
      << ",\"held_bytes\":" << runtime->stats().held_bytes << "}\n";
  } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
