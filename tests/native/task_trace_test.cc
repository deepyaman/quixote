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
#include <sstream>
#include <thread>
#include <unordered_set>

using namespace quixote;
using namespace quixote::detail;

namespace {
struct TraceRow {
  uint64_t ns = 0, tid = 0, object = 0, task = 0, value = 0;
  std::string event;
};

bool ParseRow(const std::string& line, TraceRow& row) {
  std::istringstream in(line);
  std::string part;
  if (!std::getline(in, part, ',')) return false;
  row.ns = std::stoull(part);
  if (!std::getline(in, part, ',')) return false;
  row.tid = std::stoull(part);
  if (!std::getline(in, row.event, ',')) return false;
  if (!std::getline(in, part, ',')) return false;
  row.object = std::stoull(part);
  if (!std::getline(in, part, ',')) return false;
  row.task = std::stoull(part);
  if (!std::getline(in, part)) return false;
  row.value = std::stoull(part);
  return true;
}
}  // namespace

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
  // Admit a second Collect() query while the single CPU worker is held by the
  // first, wait until ShouldYield() confirms it is queued, then return Ready so
  // ClaimCpuDirectLocked() performs a direct cross-query handoff and verify
  // output_publish attributes to the second query in both detail modes.
  uint64_t first_query_obj = 0, second_caller_id = 0;
  {
    const Schema schema{{{"x", Type::Int64, true, {}}}, {}};
    auto table = Table::FromBatches(schema, {FixtureBatch(schema, {{4, 5}})});
    std::latch entered(1);
    int first_turns = 0;
    auto first = RuntimeAccess::Start(session, [&](QueryState& query, std::size_t) {
      if (++first_turns == 1) {
        entered.count_down();
        while (!query.ShouldYield()) std::this_thread::yield();
        return InvokeResult::Ready;
      }
      return InvokeResult::Finished;
    });
    first_query_obj = uint64_t(reinterpret_cast<uintptr_t>(first.get()));
    entered.wait();
    std::optional<Table> second_result;
    std::thread second_thread([&] {
      task_trace::CallerScope caller(true, 2);
      second_caller_id = task_trace::CallerID();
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
  CHECK(static_cast<bool>(std::getline(file, line)));  // JSON metadata
  CHECK(static_cast<bool>(std::getline(file, line)) && line == "ns,tid,event,object,task,value");
  std::size_t submitted = 0, settled = 0, released = 0, published = 0, pulled = 0;
  std::size_t worker_cpu = 0, caller_cpu = 0;
  std::size_t owners = 0, constructed = 0, built = 0, initialized = 0;
  std::size_t zstd_begin = 0, zstd_end = 0;
  uint64_t second_query_obj = 0;
  std::size_t first_create_idx = 0;
  bool found_first_create = false;
  uint64_t first_worker_tid = 0, first_worker_end_ns = 0;
  uint64_t first_done_ns = 0, second_admit_ns = 0;
  std::size_t first_published = 0, second_published = 0;
  bool direct_handoff_submit = false, direct_handoff_begin = false;
  std::unordered_set<uint64_t> invoked_tasks, ended_tasks;
  std::vector<TraceRow> rows;
  while (std::getline(file, line)) {
    TraceRow row;
    CHECK(ParseRow(line, row));
    if (row.event == "query_create" && row.object == first_query_obj && row.task == 0) {
      first_create_idx = rows.size();
      found_first_create = true;
    }
    if (row.event == "query_create" && row.task == second_caller_id) {
      CHECK(second_query_obj == 0);
      second_query_obj = row.object;
    }
    rows.push_back(row);
  }
  CHECK(found_first_create && second_query_obj != 0 && second_query_obj != first_query_obj);
  for (std::size_t i = 0; i < rows.size(); ++i) {
    const auto& row = rows[i];
    submitted += row.event == "task_submit";
    settled += row.event == "worker_end";
    released += row.event == "captures_released";
    published += row.event == "output_publish";
    pulled += row.event == "output_wait_ready";
    worker_cpu += row.event == "worker_cpu";
    caller_cpu += row.event == "caller_cpu";
    owners += row.event == "initialization_owner";
    constructed += row.event == "initialization_constructed";
    built += row.event == "initialization_built";
    initialized += row.event == "initialization_end";
    zstd_begin += row.event == "zstd_begin";
    zstd_end += row.event == "zstd_end";
    if (row.event == "output_publish") {
      CHECK(queries_only || initialized >= 1);
      if (i >= first_create_idx) {
        first_published += row.object == first_query_obj;
        second_published += row.object == second_query_obj;
      }
    }
    if (i >= first_create_idx) {
      if (row.event == "query_done" && row.object == first_query_obj) first_done_ns = row.ns;
      if (row.event == "query_admit" && row.object == second_query_obj) second_admit_ns = row.ns;
      if (row.event == "worker_end" && row.object == first_query_obj && first_worker_tid == 0) {
        first_worker_tid = row.tid;
        first_worker_end_ns = row.ns;
      }
    }
    if (row.event == "invoke_begin") CHECK(invoked_tasks.insert(row.task).second);
    if (row.event == "worker_end") CHECK(ended_tasks.insert(row.task).second);
  }
#ifndef QUIXOTE_TEST_TBB
  if (!queries_only) {
    CHECK(first_worker_tid != 0 && first_worker_end_ns != 0);
    for (std::size_t i = first_create_idx; i < rows.size(); ++i) {
      const auto& row = rows[i];
      if (row.object == second_query_obj && row.event == "task_submit" && row.tid == first_worker_tid)
        direct_handoff_submit = true;
      if (row.object == second_query_obj && row.event == "worker_begin" &&
          row.tid == first_worker_tid && row.ns == first_worker_end_ns)
        direct_handoff_begin = true;
    }
    CHECK(direct_handoff_submit && direct_handoff_begin);
  }
#else
  (void)first_worker_tid;
  (void)first_worker_end_ns;
  (void)direct_handoff_submit;
  (void)direct_handoff_begin;
#endif
  CHECK(first_done_ns != 0 && second_admit_ns != 0 && second_admit_ns <= first_done_ns);
  CHECK(first_published == 0 && second_published == 1);
  CHECK((queries_only ? submitted == 0 : submitted >= 5) && settled == submitted && released == submitted);
  CHECK(published == 2 && pulled == 2);
  CHECK(worker_cpu == submitted && caller_cpu == 3);
  CHECK(owners == (queries_only ? 0 : 2) && constructed == owners && built == owners && initialized == owners);
#ifdef QUIXOTE_TEST_PARQUET
  CHECK(zstd_begin == (queries_only ? 0 : 3) && zstd_end == zstd_begin);
#endif
  std::cout << path << '\n';
}
