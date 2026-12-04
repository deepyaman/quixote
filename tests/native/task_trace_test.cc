// SPDX-License-Identifier: Apache-2.0
#include "check.h"
#include "array_fixture.h"
#include "runtime_factory.h"
#include "runtime.h"
#include "task_trace.h"
#include "quixote/query.h"
#ifdef QUIXOTE_TEST_PARQUET
#include "parquet/column.h"
#include <array>
#include <limits>
#endif
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <latch>
#include <thread>

using namespace quixote;
using namespace quixote::detail;

int main(int argc, char** argv) {
  CHECK(argc == 2 || argc == 3);
  const bool queries_only = argc == 3 && std::string(argv[2]) == "queries";
  const bool overflow = argc == 3 && std::string(argv[2]) == "overflow";
  CHECK(argc == 2 || queries_only || overflow);
  CHECK(setenv("QUIXOTE_TASK_TRACE_DETAIL", queries_only ? "queries" : "tasks", 1) == 0);
  task_trace::Recorder recorder(argv[1], overflow ? 1 : 4096);
  auto runtime = MakeTestRuntime({1, 1, 1 << 20});
  Session session(runtime, 1 << 18);
  recorder.Start();
  int value = 0;
  {
    task_trace::CallerScope caller(true);
    auto query = RuntimeAccess::Start(session, [&](QueryState& query, std::size_t index) {
      if (!value) {
        query.StartIO(index, [&] { value = 137; });
        return InvokeResult::Waiting;
      }
      CHECK(value == 137);
#ifdef QUIXOTE_TEST_PARQUET
      parquet_scan::ZstdDecoder decoder(query.budget());
      // A valid 3.75 GiB advertised window with four raw bytes needs tiny storage.
      const unsigned char frame[]{0x28, 0xb5, 0x2f, 0xfd, 0, 0xaf,
                                  0x21, 0, 0, 7, 11, 22, 33};
      const std::array<std::byte, 4> expected{std::byte{7}, std::byte{11},
                                           std::byte{22}, std::byte{33}};
      std::array<std::byte, 4> decoded{};
      for (int i = 0; i != 2; ++i) {
        decoder.Begin(std::as_bytes(std::span(frame)), decoded);
        auto bytes = std::numeric_limits<std::size_t>::max();
        CHECK(decoder.Advance(bytes));
        CHECK(decoded == expected);
      }
      bool rejected = false;
      try {
        decoder.Begin({}, decoded);
        auto bytes = std::numeric_limits<std::size_t>::max();
        (void)decoder.Advance(bytes);
      }
      catch (const EngineError& error) { rejected = error.code() == ErrorCode::Invalid; }
      CHECK(rejected);
#endif
      return InvokeResult::Finished;
    });
    query->Wait();
  }
  {
    task_trace::CallerScope caller(false, 1);
    const Schema schema{{{"x", Type::Int64, true, {}}}, {}};
    auto result = session.FromTable(Table::FromBatches(schema, {FixtureBatch(schema, {{3, {}, 8}})}))
        .Select({Col("x").Sum()}).Collect();
    CHECK(Values(result) == (std::vector<Cell>{11}));
  }
  // Exercise cross-query direct handoff on a single CPU worker and verify
  // output publication attributes to the handed-off query in both detail modes.
  {
    const Schema schema{{{"x", Type::Int64, true, {}}}, {}};
    auto table = Table::FromBatches(schema, {FixtureBatch(schema, {{4, 5}})});
    std::latch entered(1), second_queued(1);
    int first_turns = 0;
    auto first = RuntimeAccess::Start(session, [&](QueryState&, std::size_t) {
      if (++first_turns == 1) {
        entered.count_down();
        second_queued.wait();
        return InvokeResult::Ready;
      }
      return InvokeResult::Finished;
    });
    entered.wait();
    std::optional<Table> second_result;
    std::thread second_thread([&] {
      task_trace::CallerScope caller(true, 2);
      second_queued.count_down();
      second_result = session.FromTable(table).Select({Col("x").Sum()}).Collect();
    });
    second_thread.join();
    first->Wait();
    CHECK(second_result && Values(*second_result) == (std::vector<Cell>{9}));
  }
  runtime->Close();
  CHECK(value == 137 && runtime->stats().active_reserved_bytes == 0);
  std::string path;
  try {
    path = recorder.Save();
  } catch (const std::runtime_error& error) {
    CHECK(overflow && std::string(error.what()).find("overflow") != std::string::npos);
    return 0;
  }
  CHECK(!overflow);
  std::ifstream file(path);
  std::string line;
  std::size_t submitted = 0, settled = 0, released = 0, published = 0, pulled = 0;
  std::size_t worker_cpu = 0, caller_cpu = 0;
  std::size_t owners = 0, constructed = 0, built = 0, initialized = 0;
  std::size_t zstd_begin = 0, zstd_end = 0;
  while (std::getline(file, line)) {
    submitted += line.find(",task_submit,") != std::string::npos;
    settled += line.find(",worker_end,") != std::string::npos;
    released += line.find(",captures_released,") != std::string::npos;
    published += line.find(",output_publish,") != std::string::npos;
    pulled += line.find(",output_wait_ready,") != std::string::npos;
    worker_cpu += line.find(",worker_cpu,") != std::string::npos;
    caller_cpu += line.find(",caller_cpu,") != std::string::npos;
    owners += line.find(",initialization_owner,") != std::string::npos;
    constructed += line.find(",initialization_constructed,") != std::string::npos;
    built += line.find(",initialization_built,") != std::string::npos;
    initialized += line.find(",initialization_end,") != std::string::npos;
    zstd_begin += line.find(",zstd_begin,") != std::string::npos;
    zstd_end += line.find(",zstd_end,") != std::string::npos;
    if (line.find(",output_publish,") != std::string::npos)
      CHECK(queries_only || initialized >= 1);
  }
  CHECK((queries_only ? submitted == 0 : submitted >= 5) && settled == submitted && released == submitted);
  CHECK(published == 2 && pulled == 2);
  CHECK(worker_cpu == submitted && caller_cpu == 3);
  CHECK(owners == (queries_only ? 0 : 2) && constructed == owners && built == owners && initialized == owners);
#ifdef QUIXOTE_TEST_PARQUET
  CHECK(zstd_begin == (queries_only ? 0 : 3) && zstd_end == zstd_begin);
#endif
  std::cout << path << '\n';
}
