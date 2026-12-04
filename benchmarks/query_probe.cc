// SPDX-License-Identifier: MIT
#include <arrow/api.h>
#include <arrow/acero/exec_plan.h>
#include <arrow/acero/options.h>
#include <arrow/compute/initialize.h>
#include <arrow/io/file.h>
#include <arrow/util/thread_pool.h>
#include <parquet/arrow/reader.h>
#include <quixote/arrow.h>
#include <quixote/parquet.h>
#include <quixote/tbb.h>
#include <sys/resource.h>
#include <dlfcn.h>
#include <atomic>
#include <array>
#include <chrono>
#include <bit>
#include <cstring>
#include <filesystem>
#include <functional>
#include <iomanip>
#include <iostream>
#include <latch>
#include <limits>
#include <optional>
#include <thread>
#include <variant>
#include "trace.h"
#include "query_cancellation.h"
#include "task_trace.h"
#include "native_thread_id.h"
#include "io_cache.h"
#include <cstdlib>

namespace qe = quixote;
using Clock = std::chrono::steady_clock;
void Check(arrow::Status status) {
  if (!status.ok()) throw std::runtime_error(status.ToString());
}
template <class T> T Take(arrow::Result<T> result) {
  Check(result.status()); return std::move(result).ValueUnsafe();
}
struct Config {
  std::string engine = "quixote", input = "memory", mode = "project", path, profile, trace;
  std::optional<std::string> cold_copy;
  bool warm_header = false;
  int64_t rows = 4194304, null_every = 0, iterations = 100, cpu = 5, io = 3, contexts = 8;
  int64_t clients = 1, query_mib = 512, runtime_mib = 1024;
  int64_t parked_queries = 0;
  int64_t short_queries = 0, short_rows = 4096, short_start_us = 100000;
  int64_t short_period_us = 2000, short_query_mib = 8;
  std::optional<int64_t> cancel_after_us;
};
Config Parse(int argc, char** argv) {
  Config c;
  for (int i = 1; i < argc; ++i) {
    const std::string arg(argv[i]);
    const auto pos = arg.find('=');
    if (pos == std::string::npos) throw std::runtime_error("expected --key=value");
    const auto name = arg.substr(0, pos), value = arg.substr(pos + 1);
    if (name == "--engine") c.engine = value;
    else if (name == "--input") c.input = value;
    else if (name == "--mode") c.mode = value;
    else if (name == "--path") c.path = value;
    else if (name == "--profile") c.profile = value;
    else if (name == "--trace") c.trace = value;
    else if (name == "--cold-copy") c.cold_copy = value;
    else if (name == "--warm-header") {
      if (value != "0" && value != "1") throw std::runtime_error("warm-header must be 0 or 1");
      c.warm_header = value == "1";
    }
    else {
      size_t used = 0;
      const auto n = std::stoll(value, &used);
      if (used != value.size()) throw std::runtime_error("invalid numeric argument");
      if (name == "--rows") c.rows = n;
      else if (name == "--null-every") c.null_every = n;
      else if (name == "--iterations") c.iterations = n;
      else if (name == "--cpu") c.cpu = n;
      else if (name == "--io") c.io = n;
      else if (name == "--contexts") c.contexts = n;
      else if (name == "--clients") c.clients = n;
      else if (name == "--query-mib") c.query_mib = n;
      else if (name == "--runtime-mib") c.runtime_mib = n;
      else if (name == "--parked-queries") c.parked_queries = n;
      else if (name == "--cancel-after-us") c.cancel_after_us = n;
      else if (name == "--short-queries") c.short_queries = n;
      else if (name == "--short-rows") c.short_rows = n;
      else if (name == "--short-start-us") c.short_start_us = n;
      else if (name == "--short-period-us") c.short_period_us = n;
      else if (name == "--short-query-mib") c.short_query_mib = n;
      else throw std::runtime_error("unknown argument: " + name);
    }
  }
  if ((c.engine != "quixote" && c.engine != "tbb" && c.engine != "acero") ||
      (c.input != "memory" && c.input != "parquet") ||
      (c.mode != "project" && c.mode != "sum") || c.rows < 0 || c.null_every < 0 ||
      c.iterations <= 0 || c.cpu <= 0 || c.io <= 0 || c.contexts <= 0 ||
      c.clients <= 0 || (!c.cancel_after_us && c.clients > c.iterations) ||
      c.query_mib <= 0 || c.query_mib > 1024 ||
      c.runtime_mib <= 0 || c.runtime_mib > 1024 ||
      (c.engine == "acero" && c.runtime_mib != 1024) ||
      c.parked_queries < 0 || c.parked_queries > 4096 ||
      (c.parked_queries && (c.engine == "acero" || c.cancel_after_us || !c.trace.empty())) ||
      c.short_queries < 0 || c.short_rows < 0 || c.short_start_us < 0 || c.short_period_us < 0 ||
      c.short_query_mib <= 0 || c.short_query_mib > 1024 ||
      (c.input == "parquet" && (c.path.empty() || c.engine == "acero")))
    throw std::runtime_error("invalid workload configuration (file Acero uses the preserved control)");
  if (c.cancel_after_us && (*c.cancel_after_us < 0 || *c.cancel_after_us > 1000000 ||
      c.short_queries || !c.trace.empty()))
    throw std::runtime_error("cancellation requires no scheduled shorts or wrapper, and 0..1000000 us");
  constexpr auto max = std::numeric_limits<int64_t>::max();
  if (c.short_queries > max - c.clients ||
      (c.short_queries > 1 && c.short_period_us > (max - c.short_start_us) / (c.short_queries - 1)))
    throw std::runtime_error("short arrival schedule overflows");
  if (!c.trace.empty() && (c.engine == "acero" || !std::filesystem::path(c.trace).is_absolute() ||
                          std::filesystem::exists(c.trace)))
    throw std::runtime_error("trace requires Quixote and a new absolute output path");
  if (c.cold_copy && (c.cold_copy->empty() || c.input != "parquet" ||
      c.iterations != 1 || c.clients != 1 || c.cancel_after_us))
    throw std::runtime_error("cold copy requires Parquet, one timed query and caller, and no cancellation");
  if (c.warm_header && !c.cold_copy) throw std::runtime_error("warm header requires a cold copy");
  return c;
}
std::shared_ptr<arrow::Table> Input(const Config& c) {
  auto* pool = arrow::system_memory_pool();
  if (c.input == "parquet") {
    auto file = Take(arrow::io::ReadableFile::Open(c.path, pool));
    auto reader = Take(parquet::arrow::OpenFile(file, pool));
    return Take(reader->ReadTable({0, 1}));
  }
  arrow::Int64Builder x(pool), y(pool);
  Check(x.Reserve(c.rows)); Check(y.Reserve(c.rows));
  for (int64_t i = 0; i < c.rows; ++i) {
    if (c.null_every && i % c.null_every == 0) x.UnsafeAppendNull();
    else x.UnsafeAppend(i % 1024);
    if (c.null_every && i % c.null_every == c.null_every - 1) y.UnsafeAppendNull();
    else y.UnsafeAppend(2 * (i % 1024) + 1);
  }
  return arrow::Table::Make(arrow::schema({arrow::field("x", arrow::int64(), c.null_every != 0),
      arrow::field("y", arrow::int64(), c.null_every != 0)}), {Take(x.Finish()), Take(y.Finish())});
}
using Cells = std::vector<std::optional<int64_t>>;
// Scalar oracle is independent of the candidate kernels and Acero expressions.
Cells Expected(const arrow::Table& input, const Config& c) {
  Cells result;
  uint64_t total = 0, valid = 0;
  arrow::TableBatchReader reader(input);
  while (auto batch = Take(reader.Next())) {
    const auto& x = static_cast<const arrow::Int64Array&>(*batch->GetColumnByName("x"));
    const auto& y = static_cast<const arrow::Int64Array&>(*batch->GetColumnByName("y"));
    for (int64_t i = 0; i < batch->num_rows(); ++i) {
      if (x.IsNull(i) || x.Value(i) >= 512) continue;
      std::optional<int64_t> value;
      if (!y.IsNull(i)) {
        value = std::bit_cast<int64_t>(uint64_t(x.Value(i)) + uint64_t(y.Value(i)));
        total += uint64_t(*value); ++valid;
      }
      if (c.mode == "project") result.push_back(value);
    }
  }
  if (c.mode == "sum") result.push_back(valid ? std::optional<int64_t>(std::bit_cast<int64_t>(total)) : std::nullopt);
  return result;
}
using Result = std::variant<qe::Table, std::shared_ptr<arrow::Table>>;
qe::Table Import(const arrow::Table& input, const Config& c) {
  std::vector<qe::Batch> batches;
  arrow::TableBatchReader reader(input);
  // Match the Acero source morsel size, including a short final batch.
  reader.set_chunksize(32768);
  while (auto batch = Take(reader.Next())) batches.push_back(qe::FromArrow(batch));
  const qe::Schema schema{{{"x", qe::Type::Int64, c.null_every != 0, {}},
                           {"y", qe::Type::Int64, c.null_every != 0, {}}}, {}};
  return qe::Table::FromBatches(schema, std::move(batches));
}
arrow::acero::Declaration AceroDeclaration(const std::shared_ptr<arrow::Table>& input,
                                          bool sum) {
  using namespace arrow::acero;
  using arrow::compute::call;
  using arrow::compute::field_ref;
  using arrow::compute::literal;
  std::vector<Declaration> nodes;
  nodes.emplace_back("table_source", TableSourceNodeOptions(input, 32768));
  nodes.emplace_back("filter", FilterNodeOptions(call("less", {field_ref("x"), literal(int64_t{512})})));
  nodes.emplace_back("project", ProjectNodeOptions({call("add", {field_ref("x"), field_ref("y")})}, {"value"}));
  if (sum) nodes.emplace_back("aggregate", AggregateNodeOptions(
      {arrow::compute::Aggregate("sum", arrow::FieldRef("value"), "value")}));
  return Declaration::Sequence(std::move(nodes));
}
Result Acero(const std::shared_ptr<arrow::Table>& input, bool sum,
             arrow::MemoryPool* pool, arrow::internal::Executor* executor) {
  arrow::compute::ExecContext context(pool, executor);
  // Table-source ordering is preserved by the default collecting sink.
  return Take(arrow::acero::DeclarationToTableAsync(AceroDeclaration(input, sum), context).result());
}
Cells Validate(const Result& result, const Cells& expected) {
  std::vector<std::shared_ptr<arrow::RecordBatch>> batches;
  if (auto* native = std::get_if<qe::Table>(&result)) {
    for (const auto& batch : native->batches()) batches.push_back(qe::ToArrow(batch));
  } else {
    arrow::TableBatchReader reader(*std::get<std::shared_ptr<arrow::Table>>(result));
    while (auto batch = Take(reader.Next())) batches.push_back(std::move(batch));
  }
  Cells actual;
  for (const auto& batch : batches) {
    Check(batch->ValidateFull());
    if (batch->num_columns() != 1) throw std::runtime_error("expected one output column");
    const auto& array = static_cast<const arrow::Int64Array&>(*batch->column(0));
    for (int64_t i = 0; i < array.length(); ++i)
      actual.push_back(array.IsNull(i) ? std::nullopt : std::optional<int64_t>(array.Value(i)));
  }
  if (actual != expected) throw std::runtime_error("ordered output differs from scalar oracle");
  return actual;
}
double Cpu() {
  rusage r{};
  if (getrusage(RUSAGE_SELF, &r)) throw std::runtime_error("getrusage failed");
  return r.ru_utime.tv_sec + r.ru_stime.tv_sec + (r.ru_utime.tv_usec + r.ru_stime.tv_usec) / 1e6;
}
// Load the existing profiler only for separate diagnostic runs via LD_PRELOAD.
class Profile {
 public:
  explicit Profile(const std::string& path) {
    if (path.empty()) return;
    if (!std::filesystem::path(path).is_absolute() || std::filesystem::exists(path))
      throw std::runtime_error("profile path must be absolute and new");
    auto start = reinterpret_cast<int (*)(const char*)>(dlsym(RTLD_DEFAULT, "ProfilerStart"));
    stop_ = reinterpret_cast<void (*)()>(dlsym(RTLD_DEFAULT, "ProfilerStop"));
    if (!start || !stop_) throw std::runtime_error("preload libprofiler to collect a CPU profile");
    if (!start(path.c_str())) throw std::runtime_error("ProfilerStart failed");
  }
  ~Profile() { Stop(); }
  void Stop() { if (stop_) { stop_(); stop_ = nullptr; } }
 private:
  void (*stop_)() = nullptr;
};
void PrintCancellation(const Config& c, int64_t rows, const probe::CancellationReport& report,
                       double elapsed, double cpu, qe::Runtime* runtime,
                       const arrow::ProxyMemoryPool& pool) {
  std::cout << std::setprecision(12) << "{\"engine\":\"" << c.engine
    << "\",\"input\":\"" << c.input << "\",\"mode\":\"" << c.mode
    << "\",\"allocator\":\"system\",\"cpu_threads\":" << c.cpu
    << ",\"io_threads\":" << (runtime ? c.io : 0)
    << ",\"contexts\":" << (runtime ? c.contexts : 0) << ",\"rows\":" << rows
    << ",\"null_every\":" << c.null_every
    << ",\"iterations\":" << c.iterations << ",\"clients\":" << c.clients
    << ",\"query_mib\":" << (runtime ? c.query_mib : 0)
    << ",\"runtime_mib\":" << (runtime ? c.runtime_mib : 0)
    << ",\"query_prepared\":true,\"query_construction_timed\":false,\"execution_setup_timed\":true"
    << ",\"completion_scope\":\"public_query_completion\",\"cancel_after_us\":" << *c.cancel_after_us
    << ",\"elapsed_s\":" << elapsed << ",\"long_elapsed_s\":" << elapsed << ",\"cpu_s\":" << cpu
    << ",\"attempted_queries\":" << report.samples.size()
    << ",\"cancelled_queries\":" << report.cancelled << ",\"completed_queries\":" << report.completed
    << ",\"unrelated_verified\":" << report.unrelated_verified
    << ",\"session_reuse_verified\":" << (runtime ? 1 : 0) << ",\"plan_reuse_verified\":1";
  if (runtime) {
    const auto stats = runtime->stats();
    std::cout << ",\"memory_accounting\":\"quixote\",\"working_bytes\":" << stats.working_live_bytes
      << ",\"active_reserved_bytes\":" << stats.active_reserved_bytes << ",\"held_bytes\":" << stats.held_bytes
      << ",\"metadata_bytes\":" << stats.metadata_logical_bytes
      << ",\"imported_bytes\":" << stats.imported_logical_bytes;
  } else {
    std::cout << ",\"memory_accounting\":\"arrow_execution_pool_only\",\"working_bytes\":null"
      << ",\"active_reserved_bytes\":null,\"metadata_bytes\":null,\"imported_bytes\":null"
      << ",\"arrow_pool_bytes\":" << pool.bytes_allocated()
      << ",\"arrow_pool_peak_bytes\":" << pool.max_memory();
  }
  std::cout << ",\"short_samples\":[],\"cancel_samples\":[";
  for (size_t i = 0; i < report.samples.size(); ++i) {
    const auto& s = report.samples[i];
    if (i) std::cout << ',';
    std::cout << "{\"index\":" << s.index << ",\"issue_ns\":" << s.issue_ns
      << ",\"scheduled_ns\":" << s.scheduled_ns << ",\"request_begin_ns\":" << s.request_begin_ns
      << ",\"request_return_ns\":" << s.request_return_ns << ",\"observed_ns\":" << s.observed_ns
      << ",\"released_ns\":" << s.released_ns
      << ",\"outcome\":\"" << (s.cancelled ? "cancelled" : "completed") << "\"}";
  }
  std::cout << "],\"executor_settlements\":[";
  for (size_t i = 0; i < report.executor_settlements.size(); ++i) {
    const auto& s = report.executor_settlements[i];
    if (i) std::cout << ',';
    std::cout << "{\"trial\":" << s.trial << ",\"pending_before\":" << s.pending_before
      << ",\"pending_after\":" << s.pending_after << ",\"begin_ns\":" << s.begin_ns
      << ",\"finished_ns\":" << s.finished_ns << '}';
  }
  std::cout << "]}\n";
}
int main(int argc, char** argv) {
  try {
    const auto c = Parse(argc, argv);
    std::string execution_path = c.path;
    QUIXOTE_TRACE(
      const char* task_trace_directory = std::getenv("QUIXOTE_TASK_TRACE_DIR");
      qe::detail::task_trace::Recorder task_recorder(task_trace_directory ? task_trace_directory : "", 8 * 1024 * 1024);
      if (task_recorder.enabled() && (!c.trace.empty() || (c.engine != "quixote" && c.engine != "tbb")))
        throw std::runtime_error("task tracing requires an unwrapped Quixote executor");
    )
    probe::Trace trace;
    probe::trace = &trace;
    probe::tbb = c.engine == "tbb";
    Check(arrow::compute::Initialize());
    auto input = Input(c);
    const auto rows = input->num_rows();
    const auto expected = Expected(*input, c);
    // Setup and complete correctness checks are outside the timed region.
    // Outlive the runtime, including its exceptional-path drain.
    std::unique_ptr<probe::io_cache::ColdCopy> cold_copy;
    std::shared_ptr<qe::Runtime> runtime;
    std::unique_ptr<qe::Session> session;
    // Worker cleanup can still release buffers after the result future is ready.
    arrow::ProxyMemoryPool pool(arrow::system_memory_pool());
    std::shared_ptr<arrow::internal::ThreadPool> executor;
    std::function<Result()> execute;
    std::vector<qe::ResultStream> parked;
    uint64_t parked_reserved = 0, parked_metadata = 0;
    if (c.engine != "acero") {
      qe::RuntimeOptions options{size_t(c.cpu), size_t(c.io), uint64_t(c.runtime_mib) << 20};
      runtime = !c.trace.empty() ? qe::detail::RuntimeAccess::Make(options, probe::MakeExecutor)
          : c.engine == "tbb" ? qe::MakeTbbRuntime(options) : qe::Runtime::Make(options);
      session = std::make_unique<qe::Session>(runtime, uint64_t(c.query_mib) << 20);
      std::optional<qe::Table> table;
      if (c.input == "memory") table.emplace(Import(*input, c));
      if (c.cancel_after_us) {
        auto query = (table ? session->FromTable(*table) : qe::ScanParquet(*session, c.path))
            .Filter(qe::Col("x").Less(qe::Lit(int64_t{512})));
        auto expression = qe::Col("x").Add(qe::Col("y"));
        if (c.mode == "sum") expression = expression.Sum();
        query = query.Select({expression.Alias("value")});
        qe::Session other(runtime, 8ULL << 20);
        auto small_config = c;
        small_config.input = "memory";
        small_config.rows = 8;
        small_config.null_every = 0;
        auto small = Input(small_config);
        auto retry = other.FromTable(Import(*small, small_config))
            .Filter(qe::Col("x").Less(qe::Lit(int64_t{512})))
            .Select({qe::Col("x").Add(qe::Col("y")).Sum().Alias("value")});
        const Cells retry_expected{int64_t{92}};
        const auto validate = [&](const qe::Table& value) { Validate(Result{value}, expected); };
        const auto validate_retry = [&](const qe::Table& value) { Validate(Result{value}, retry_expected); };
        validate(query.Collect({{}, size_t(c.contexts)}));
        validate_retry(retry.Collect({{}, 1}));
        input.reset();
        small.reset();
        Profile profile(c.profile);
        QUIXOTE_TRACE(task_recorder.Start();)
        const auto cpu_start = Cpu();
        const auto start = Clock::now();
        const auto report = probe::MeasureCancellation(
            {size_t(c.iterations), size_t(c.clients), size_t(c.contexts),
             std::chrono::microseconds{*c.cancel_after_us}},
            *session, *runtime, query, retry, validate, validate_retry);
        const auto elapsed = std::chrono::duration<double>(Clock::now() - start).count();
        const auto cpu = Cpu() - cpu_start;
        profile.Stop();
        runtime->Close();
        QUIXOTE_TRACE(task_recorder.Save();)
        PrintCancellation(c, rows, report, elapsed, cpu, runtime.get(), pool);
        return 0;
      }
      execute = [&, table]() -> Result {
        auto query = table ? session->FromTable(*table) : c.trace.empty()
            ? qe::ScanParquet(*session, execution_path) : probe::Scan(*session, execution_path);
        query = query.Filter(qe::Col("x").Less(qe::Lit(int64_t{512})));
        auto expr = qe::Col("x").Add(qe::Col("y"));
        if (c.mode == "sum") expr = expr.Sum();
        return query.Select({expr.Alias("value")}).Collect({{}, size_t(c.contexts)});
      };
      if (c.input == "parquet") input.reset();
    } else {
      executor = Take(arrow::internal::ThreadPool::Make(c.cpu));
      if (c.cancel_after_us) {
        const auto query = AceroDeclaration(input, c.mode == "sum");
        auto small_config = c;
        small_config.rows = 8;
        small_config.null_every = 0;
        auto small = Input(small_config);
        const auto retry = AceroDeclaration(small, true);
        const Cells retry_expected{int64_t{92}};
        const auto validate = [&](const std::shared_ptr<arrow::Table>& value) {
          Validate(Result{value}, expected);
        };
        const auto validate_retry = [&](const std::shared_ptr<arrow::Table>& value) {
          Validate(Result{value}, retry_expected);
        };
        Validate(Acero(input, c.mode == "sum", &pool, executor.get()), expected);
        Validate(Acero(small, true, &pool, executor.get()), retry_expected);
        executor->WaitForIdle();
        Profile profile(c.profile);
        const auto cpu_start = Cpu();
        const auto start = Clock::now();
        const auto report = probe::MeasureAceroCancellation(
            {size_t(c.iterations), size_t(c.clients), 0, std::chrono::microseconds{*c.cancel_after_us}},
            query, retry, pool, *executor, validate, validate_retry);
        const auto elapsed = std::chrono::duration<double>(Clock::now() - start).count();
        const auto cpu = Cpu() - cpu_start;
        profile.Stop();
        PrintCancellation(c, rows, report, elapsed, cpu, nullptr, pool);
        return 0;
      }
      execute = [&, input]() -> Result {
        return Acero(input, c.mode == "sum", &pool, executor.get());
      };
    }
    if (c.parked_queries) {
      auto small_config = c;
      small_config.input = "memory";
      small_config.rows = 8;
      small_config.null_every = 0;
      auto small = Input(small_config);
      auto query = session->FromTable(Import(*small, small_config)).Select({qe::Col("x")});
      parked.reserve(c.parked_queries);
      for (int64_t i = 0; i < c.parked_queries; ++i) {
        parked.push_back(query.Stream({64ULL << 10, 1}));
        if (!parked.back().WaitFor(std::chrono::seconds{10}))
          throw std::runtime_error("parked stream did not publish output");
      }
      const auto stats = runtime->stats();
      parked_reserved = stats.active_reserved_bytes;
      parked_metadata = stats.metadata_logical_bytes;
      if (!parked_reserved) throw std::runtime_error("parked streams have no active reservations");
    }
    Validate(execute(), expected);
    Cells short_expected;
    std::function<Result()> execute_short;
    if (c.short_queries) {
      auto short_config = c;
      short_config.input = "memory";
      short_config.rows = c.short_rows;
      short_config.mode = "sum";
      auto short_input = Input(short_config);
      short_expected = Expected(*short_input, short_config);
      if (session) {
        execute_short = [&, table = Import(*short_input, short_config)]() -> Result {
          return session->FromTable(table).Filter(qe::Col("x").Less(qe::Lit(int64_t{512})))
              .Select({qe::Col("x").Add(qe::Col("y")).Sum().Alias("value")})
              .Collect({uint64_t(c.short_query_mib) << 20, 1});
        };
      } else {
        execute_short = [&, short_input]() -> Result {
          return Acero(short_input, true, &pool, executor.get());
        };
      }
      Validate(execute_short(), short_expected);
    }
    if (!c.trace.empty()) { probe::executor->Drain(); trace.Clear(); }
    if (c.cold_copy) {
      cold_copy = std::make_unique<probe::io_cache::ColdCopy>(c.path, *c.cold_copy);
      execution_path = cold_copy->path();
    }
    uint64_t header_warm_storage_read_bytes = 0;
    double header_warm_elapsed = 0;
    if (c.warm_header) {
      probe::io_cache::File prefix(execution_path);
      std::array<std::byte, 4> header;
      const auto before = probe::io_cache::StorageReadBytes();
      const auto start = Clock::now();
      prefix.Read(header.data(), header.size());
      header_warm_elapsed = std::chrono::duration<double>(Clock::now() - start).count();
      const auto after = probe::io_cache::StorageReadBytes();
      if (after < before) throw std::runtime_error("storage-read counter went backwards");
      header_warm_storage_read_bytes = after - before;
      if (std::memcmp(header.data(), "PAR1", header.size()))
        throw std::runtime_error("unexpected warmed Parquet header");
    }
    const uint64_t input_file_bytes = c.input == "parquet" ? std::filesystem::file_size(c.path) : 0;
    std::vector<std::optional<Result>> results(c.clients);
    std::vector<std::vector<double>> latencies(c.clients);
    std::vector<std::exception_ptr> failures(c.clients);
    std::atomic<int64_t> long_remaining{c.clients};
    struct ShortSample {
      int64_t scheduled_us = 0;
      uint64_t thread_id = 0;
      double sleep_begin_s = 0, submitted_s = 0, completed_s = 0;
      bool during_long = false;
    };
    std::vector<ShortSample> short_samples(c.short_queries);
    std::vector<std::optional<Result>> short_results(c.short_queries);
    std::vector<std::exception_ptr> short_failures(c.short_queries);
    for (int64_t client = 0; client < c.clients; ++client)
      latencies[client].reserve((c.iterations - 1 - client) / c.clients + 1);
    auto run = [&](int64_t client) {
      try {
        for (int64_t i = client; i < c.iterations; i += c.clients) {
          const auto before = Clock::now();
          QUIXOTE_TRACE(qe::detail::task_trace::CallerScope trace_caller(false, i);)
          results[client].reset();  // Include release of this caller's previous output.
          results[client].emplace(execute());
          latencies[client].push_back(std::chrono::duration<double>(Clock::now() - before).count());
        }
      } catch (...) { failures[client] = std::current_exception(); }
      --long_remaining;
    };
    Profile profile(c.profile);
    std::latch ready((c.clients > 1 ? c.clients : 0) + c.short_queries), go(1);
    bool abort_start = false;
    std::vector<std::jthread> callers, short_callers;
    double cpu_start;
    uint64_t storage_start = 0;
    Clock::time_point start;
    try {
      if (c.clients > 1) {
        for (int64_t client = 0; client < c.clients; ++client) {
          callers.emplace_back([&, client] {
            QUIXOTE_TRACE(qe::detail::task_trace::RegisterThread();)
            ready.count_down();
            go.wait();
            if (!abort_start) run(client);
          });
        }
      }
      for (int64_t i = 0; i < c.short_queries; ++i) {
        short_samples[i].scheduled_us = c.short_start_us + i * c.short_period_us;
        short_callers.emplace_back([&, i] {
          short_samples[i].thread_id = qe::detail::NativeThreadID();
          QUIXOTE_TRACE(qe::detail::task_trace::RegisterThread();)
          ready.count_down();
          go.wait();
          if (abort_start) return;
          auto& sample = short_samples[i];
          try {
            sample.sleep_begin_s = std::chrono::duration<double>(Clock::now() - start).count();
            std::this_thread::sleep_until(start + std::chrono::microseconds(sample.scheduled_us));
            sample.submitted_s = std::chrono::duration<double>(Clock::now() - start).count();
            sample.during_long = long_remaining.load() != 0;
            {
              QUIXOTE_TRACE(qe::detail::task_trace::CallerScope trace_caller(true, i);)
              short_results[i].emplace(execute_short());
            }
            sample.completed_s = std::chrono::duration<double>(Clock::now() - start).count();
          } catch (...) { short_failures[i] = std::current_exception(); }
        });
      }
      ready.wait();
      QUIXOTE_TRACE(task_recorder.Start();)
      if (c.input == "parquet") storage_start = probe::io_cache::StorageReadBytes();
      cpu_start = Cpu();
      start = Clock::now();
      if (!short_samples.empty() && short_samples.back().scheduled_us >
          std::chrono::duration_cast<std::chrono::microseconds>(Clock::time_point::max() - start).count())
        throw std::runtime_error("short arrival schedule exceeds clock range");
    } catch (...) {
      // Release already-created callers before their jthread destructors join.
      abort_start = true;
      go.count_down();
      throw;
    }
    go.count_down();
    if (c.clients == 1) run(0);
    for (auto& caller : callers) caller.join();
    const double long_elapsed = std::chrono::duration<double>(Clock::now() - start).count();
    for (auto& caller : short_callers) caller.join();
    const double elapsed = std::chrono::duration<double>(Clock::now() - start).count();
    const double cpu = Cpu() - cpu_start;
    const uint64_t storage_end = c.input == "parquet" ? probe::io_cache::StorageReadBytes() : 0;
    if (storage_end < storage_start) throw std::runtime_error("storage-read counter went backwards");
    profile.Stop();
    for (const auto& failure : failures) if (failure) std::rethrow_exception(failure);
    for (const auto& failure : short_failures) if (failure) std::rethrow_exception(failure);
    if (!c.trace.empty()) { probe::executor->Drain(); trace.Save(c.trace); }
    for (auto& stream : parked) {
      {
        auto batch = stream.Next();
        if (!batch) throw std::runtime_error("parked stream lost its output");
        Validate(Result{qe::Table::FromBatches(batch->schema(), {*batch})},
                 Cells{0, 1, 2, 3, 4, 5, 6, 7});
      }
      if (stream.Next()) throw std::runtime_error("parked stream did not finish");
      stream.Close();
    }
    parked.clear();
    QUIXOTE_TRACE(if (task_recorder.enabled()) { runtime->Close(); task_recorder.Save(); })
    const auto stats = runtime ? runtime->stats() : qe::MemoryStats{};
    const auto actual = Validate(*results[0], expected);
    for (int64_t client = 1; client < c.clients; ++client) Validate(*results[client], expected);
    for (const auto& result : short_results) Validate(*result, short_expected);
    if (cold_copy) runtime->Close();
    size_t completed = 0;
    for (const auto& samples : latencies) completed += samples.size();
    if (completed != size_t(c.iterations)) throw std::runtime_error("incomplete query work");
    uint64_t sum = 0, nulls = 0;
    for (auto value : actual) { if (value) sum += uint64_t(*value); else ++nulls; }
    uint64_t short_sum = 0, short_nulls = 0, short_during_long = 0;
    for (auto value : short_expected) { if (value) short_sum += uint64_t(*value); else ++short_nulls; }
    for (const auto& sample : short_samples) short_during_long += sample.during_long;
    rusage usage{}; getrusage(RUSAGE_SELF, &usage);
#ifdef __APPLE__
    usage.ru_maxrss /= 1024;  // macOS reports bytes; the JSON field uses KiB.
#endif
    std::cout << std::setprecision(12) << "{\"engine\":\"" << c.engine << "\",\"input\":\"" << c.input
      << "\",\"mode\":\"" << c.mode << "\",\"allocator\":\"system\",\"cpu_threads\":" << c.cpu
      << ",\"io_threads\":" << c.io << ",\"contexts\":" << c.contexts << ",\"rows\":" << rows
      << ",\"iterations\":" << c.iterations << ",\"elapsed_s\":" << elapsed << ",\"cpu_s\":" << cpu
      << ",\"clients\":" << c.clients << ",\"query_mib\":" << c.query_mib
      << ",\"runtime_mib\":" << (runtime ? c.runtime_mib : 0)
      << ",\"parked_queries\":" << c.parked_queries << ",\"parked_verified\":" << c.parked_queries
      << ",\"parked_reserved_bytes\":" << parked_reserved << ",\"parked_metadata_bytes\":" << parked_metadata
      << ",\"long_elapsed_s\":" << long_elapsed << ",\"short_queries\":" << c.short_queries
      << ",\"short_rows\":" << c.short_rows << ",\"short_query_mib\":" << c.short_query_mib
      << ",\"short_start_us\":" << c.short_start_us << ",\"short_period_us\":" << c.short_period_us
      << ",\"short_verified\":" << short_results.size() << ",\"short_result_rows\":" << short_expected.size()
      << ",\"short_result_sum\":" << std::bit_cast<int64_t>(short_sum) << ",\"short_result_nulls\":" << short_nulls
      << ",\"short_submitted_during_long\":" << short_during_long
      << ",\"completed_queries\":" << completed << ",\"validated_clients\":" << results.size()
      << ",\"query_construction_timed\":true"
      << ",\"input_cache\":\"" << (c.warm_header ? "fresh-copy-header-warmed" : cold_copy ? "fresh-uncached-copy" : c.input == "memory" ? "memory" : "warm") << '"'
      << ",\"header_warm_bytes\":" << (c.warm_header ? 4 : 0)
      << ",\"header_warm_storage_read_bytes\":" << header_warm_storage_read_bytes
      << ",\"header_warm_elapsed_s\":" << header_warm_elapsed
      << ",\"input_file_bytes\":" << input_file_bytes
      << ",\"storage_read_bytes\":";
    if (c.input == "parquet") std::cout << storage_end - storage_start; else std::cout << "null";
    std::cout
      << ",\"result_rows\":" << actual.size() << ",\"result_sum\":" << std::bit_cast<int64_t>(sum)
      << ",\"result_nulls\":" << nulls << ",\"held_bytes\":" << stats.held_bytes
      << ",\"working_bytes\":" << stats.working_live_bytes << ",\"active_reserved_bytes\":" << stats.active_reserved_bytes
      << ",\"metadata_bytes\":" << stats.metadata_logical_bytes
      << ",\"imported_bytes\":" << stats.imported_logical_bytes << ",\"arrow_pool_peak_bytes\":" << pool.max_memory()
      << ",\"process_peak_rss_kib\":" << usage.ru_maxrss << ",\"result_values\":[";
    for (size_t i = 0; i < std::min<size_t>(16, actual.size()); ++i) {
      if (i) std::cout << ',';
      if (actual[i]) std::cout << *actual[i]; else std::cout << "null";
    }
    std::cout << "],\"client_latency_s\":[";
    for (size_t client = 0; client < latencies.size(); ++client) {
      if (client) std::cout << ',';
      std::cout << '[';
      for (size_t i = 0; i < latencies[client].size(); ++i) {
        if (i) std::cout << ',';
        std::cout << latencies[client][i];
      }
      std::cout << ']';
    }
    std::cout << "],\"short_samples\":[";
    for (size_t i = 0; i < short_samples.size(); ++i) {
      const auto& sample = short_samples[i];
      if (i) std::cout << ',';
      std::cout << "{\"scheduled_us\":" << sample.scheduled_us << ",\"thread_id\":" << sample.thread_id
        << ",\"sleep_begin_s\":" << sample.sleep_begin_s << ",\"submitted_s\":" << sample.submitted_s
        << ",\"completed_s\":" << sample.completed_s << ",\"during_long\":"
        << (sample.during_long ? "true" : "false") << '}';
    }
    std::cout << "]}\n";
  } catch (const std::exception& error) {
    std::cerr << "query_probe: " << error.what() << '\n'; return 1;
  }
}
