// SPDX-License-Identifier: MIT
#include "query_cancellation.h"
#include "query_cancellation_internal.h"
#include "query.h"
#include "task_trace.h"
#include <arrow/acero/exec_plan.h>
#include <arrow/acero/options.h>
#include <arrow/compute/exec.h>
#include <arrow/memory_pool.h>
#include <arrow/util/thread_pool.h>
#include <exception>
#include <latch>
#include <limits>
#include <optional>
#include <stdexcept>
#include <thread>
#include <quixote/error.h>

namespace probe {
namespace {
using Clock = std::chrono::steady_clock;
uint64_t Now() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
      Clock::now().time_since_epoch()).count();
}
struct QuixoteBackend {
  const CancellationOptions& options;
  quixote::Session& session;
  quixote::Runtime& runtime;
  const quixote::Query& query;
  const quixote::Query& retry;
  const std::function<void(const quixote::Table&)>& validate;
  const std::function<void(const quixote::Table&)>& validate_retry;
  std::vector<std::optional<quixote::Table>> results;

  void Prepare(std::size_t clients) { results.resize(clients); }
  template<class Announce> bool Collect(std::size_t i, Announce announce) {
    auto collection = quixote::detail::QueryAccess::StartCollect(query, {{}, options.contexts});
    announce();
    results[i].emplace(collection.Finish());
    return false;
  }
  void Cancel() { session.Cancel(); }
  void Validate(std::size_t i) { validate(*results[i]); }
  void Release() { results.clear(); }
  void Settle(CancellationReport&, std::size_t) {
    const auto stats = runtime.stats();
    if (stats.working_live_bytes || stats.active_reserved_bytes || stats.held_bytes)
      throw std::runtime_error("cancellation cohort did not release its storage");
  }
  void Retry() { validate_retry(retry.Collect({{}, 1})); }
  void Reuse() { validate(query.Collect({{}, options.contexts})); }
};

void Check(const arrow::Status& status) {
  if (!status.ok()) throw std::runtime_error(status.ToString());
}
template<class T> T Take(arrow::Result<T> result) {
  Check(result.status());
  return std::move(result).ValueUnsafe();
}
struct AceroRun {
  std::shared_ptr<arrow::acero::ExecPlan> plan;
  arrow::Future<std::shared_ptr<arrow::Table>> result;
};
AceroRun StartAcero(const arrow::acero::Declaration& query, arrow::MemoryPool& pool,
                    arrow::internal::ThreadPool& executor) {
  using namespace arrow::acero;
  arrow::compute::ExecContext context(&pool, &executor);
  QueryOptions options;
  options.memory_pool = &pool;
  auto plan = Take(ExecPlan::Make(options, context));
  auto output = std::make_shared<std::shared_ptr<arrow::Table>>();
  TableSinkNodeOptions sink(output.get());
  sink.sequence_output = options.sequence_output;
  auto declaration = Declaration::Sequence({query, {"table_sink", sink}});
  Take(declaration.AddToPlan(plan.get()));
  Check(plan->Validate());
  plan->StartProducing();
  // Match DeclarationToTableAsync: the sink's output pointer outlives all tasks.
  auto result = plan->finished().Then([plan, output] { return *output; });
  return {std::move(plan), std::move(result)};
}
struct AceroBackend {
  const arrow::acero::Declaration& query;
  const arrow::acero::Declaration& retry;
  arrow::MemoryPool& pool;
  arrow::internal::ThreadPool& executor;
  const std::function<void(const std::shared_ptr<arrow::Table>&)>& validate;
  const std::function<void(const std::shared_ptr<arrow::Table>&)>& validate_retry;
  std::vector<AceroRun> runs;
  std::vector<std::shared_ptr<arrow::Table>> results;

  void Prepare(std::size_t clients) { runs.resize(clients); results.resize(clients); }
  template<class Announce> bool Collect(std::size_t i, Announce announce) {
    runs[i] = StartAcero(query, pool, executor);
    announce();
    const auto& result = runs[i].result.result();
    if (result.status().IsCancelled()) return true;
    Check(result.status());
    results[i] = result.ValueUnsafe();
    return false;
  }
  void Cancel() { for (auto& run : runs) if (run.plan) run.plan->StopProducing(); }
  void Validate(std::size_t i) { validate(results[i]); }
  void Release() { results.clear(); runs.clear(); }
  void Idle() {
    executor.WaitForIdle();
    if (pool.bytes_allocated())
      throw std::runtime_error("Acero cancellation retained execution buffers");
  }
  void Settle(CancellationReport& report, std::size_t trial) {
    const auto begin = Now();
    const auto pending = executor.GetNumTasks();
    Idle();
    report.executor_settlements.push_back({trial, pending, executor.GetNumTasks(), begin, Now()});
  }
  void RunAndValidate(const arrow::acero::Declaration& declaration,
      const std::function<void(const std::shared_ptr<arrow::Table>&)>& check) {
    {
      auto run = StartAcero(declaration, pool, executor);
      check(Take(run.result.result()));
    }
    Idle();
  }
  void Retry() { RunAndValidate(retry, validate_retry); }
  void Reuse() { RunAndValidate(query, validate); }
};

}  // namespace
CancellationReport MeasureCancellation(const CancellationOptions& options,
    quixote::Session& session, quixote::Runtime& runtime, const quixote::Query& query,
    const quixote::Query& retry,
    const std::function<void(const quixote::Table&)>& validate,
    const std::function<void(const quixote::Table&)>& validate_retry) {
  if (!options.contexts) throw std::invalid_argument("invalid cancellation context count");
  QuixoteBackend backend{options, session, runtime, query, retry, validate, validate_retry, {}};
  return cohort::Measure(options, backend);
}
CancellationReport MeasureAceroCancellation(const CancellationOptions& options,
    const arrow::acero::Declaration& query, const arrow::acero::Declaration& retry,
    arrow::MemoryPool& pool, arrow::internal::ThreadPool& executor,
    const std::function<void(const std::shared_ptr<arrow::Table>&)>& validate,
    const std::function<void(const std::shared_ptr<arrow::Table>&)>& validate_retry) {
  AceroBackend backend{query, retry, pool, executor, validate, validate_retry, {}, {}};
  return cohort::Measure(options, backend);
}
}  // namespace probe
