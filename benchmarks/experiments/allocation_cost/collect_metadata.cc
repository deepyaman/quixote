// SPDX-License-Identifier: MIT
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <iostream>
#include <new>
#include <thread>
#include <vector>

#include "array_fixture.h"
#include "quixote/query.h"

namespace {
struct Counts { std::size_t calls = 0, bytes = 0; };
thread_local Counts counts;
thread_local bool tracking = false;
}

// Count only unaligned C++ allocations on the calling thread, not total heap use.
void* operator new(std::size_t bytes) {
  auto* result = std::malloc(bytes ? bytes : 1);
  if (!result) throw std::bad_alloc();
  if (tracking) { ++counts.calls; counts.bytes += bytes; }
  return result;
}
void* operator new[](std::size_t bytes) { return ::operator new(bytes); }
void operator delete(void* value) noexcept { std::free(value); }
void operator delete[](void* value) noexcept { std::free(value); }
void operator delete(void* value, std::size_t) noexcept { std::free(value); }
void operator delete[](void* value, std::size_t) noexcept { std::free(value); }

namespace {
void Calibrate() {
  std::atomic<bool> start{false}, done{false};
  std::thread other([&] {
    while (!start.load()) std::this_thread::yield();
    auto* value = ::operator new(251);
    ::operator delete(value);
    done.store(true);
  });
  counts = {};
  tracking = true;
  start.store(true);
  auto* value = ::operator new(137);
  while (!done.load()) std::this_thread::yield();
  tracking = false;
  const auto observed = counts;
  ::operator delete(value);
  other.join();
  CHECK(observed.calls == 1 && observed.bytes == 137);
}

void Measure(std::size_t fields, bool metadata, bool stream) {
  namespace qe = quixote;
  qe::Schema schema;
  std::vector<std::vector<Cell>> columns(fields, {7, 11});
  if (metadata) schema.metadata = {{"schema-key", std::string(96, 's')}};
  for (std::size_t i = 0; i < fields; ++i) {
    auto name = metadata ? std::string(64, 'x') + std::to_string(i) : "x";
    qe::Metadata tags;
    if (metadata) tags = {{std::string(48, 'k'), std::string(96, 'v')}};
    schema.fields.push_back({std::move(name), qe::Type::Int64, false, std::move(tags)});
  }
  auto runtime = qe::Runtime::Make({1, 1, 64 << 20});
  qe::Session session(runtime, 16 << 20);
  auto query = session.FromTable(qe::Table::FromBatches(schema, {FixtureBatch(schema, columns)}));
  std::vector<Counts> samples;
  samples.reserve(32);
  for (int repetition = 0; repetition <= 32; ++repetition) {
    counts = {};
    tracking = repetition != 0;
    if (stream) {
      auto result = query.Stream({.max_contexts = 1});
      tracking = false;
      if (repetition) samples.push_back(counts);
      CHECK(result.schema() == schema);
      std::vector<qe::Batch> batches;
      while (auto batch = result.Next()) batches.push_back(*batch);
      result.Close();
      CHECK(result.schema() == schema);
      const auto output = qe::Table::FromBatches(schema, std::move(batches));
      CHECK(output.num_rows() == 2);
      for (std::size_t i = 0; i < fields; ++i)
        CHECK(Values(output, i) == (std::vector<Cell>{7, 11}));
    } else {
      auto output = query.Collect({.max_contexts = 1});
      tracking = false;
      if (repetition) samples.push_back(counts);
      CHECK(output.schema() == schema && output.num_rows() == 2);
      for (std::size_t i = 0; i < fields; ++i)
        CHECK(Values(output, i) == (std::vector<Cell>{7, 11}));
    }
  }
  const auto stats = runtime->stats();
  CHECK(stats.working_live_bytes == 0 && stats.active_reserved_bytes == 0 && stats.held_bytes == 0);
  std::cout << "{\"mode\":\"" << (stream ? "stream" : "collect")
            << "\",\"fields\":" << fields << ",\"metadata\":" << metadata
            << ",\"verified\":" << samples.size() << ",\"samples\":[";
  for (std::size_t i = 0; i < samples.size(); ++i) {
    if (i) std::cout << ',';
    std::cout << "{\"calls\":" << samples[i].calls << ",\"bytes\":" << samples[i].bytes << '}';
  }
  std::cout << "]}\n";
}
}

int main() {
  try {
    Calibrate();
    for (const auto fields : {std::size_t{1}, std::size_t{64}})
      for (const bool stream : {false, true}) Measure(fields, fields != 1, stream);
  } catch (const std::exception& error) {
    tracking = false;
    std::cerr << error.what() << '\n';
    return 1;
  }
}
