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
#include <chrono>
#include <bit>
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
#include "io_cache.h"

namespace qe = quixote;
using Clock = std::chrono::steady_clock;
void Check(arrow::Status status) {
  if (!status.ok()) throw std::runtime_error(status.ToString());
}
template <class T> T Take(arrow::Result<T> result) {
  Check(result.status()); return std::move(result).ValueUnsafe();
}
struct Config {
  std::string engine = "quixote", input = "memory", mode = "project", path, profile, trace, cold_copy;
  int64_t rows = 4194304, null_every = 0, iterations = 100, cpu = 5, io = 3, contexts = 8;
  int64_t clients = 1, query_mib = 512;
  int64_t short_queries = 0, short_rows = 4096, short_start_us = 100000;
  int64_t short_period_us = 2000, short_query_mib = 8;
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
    else if (name == "--cold-copy") {
      if (value.empty()) throw std::runtime_error("cold-copy requires a destination");
      c.cold_copy = value;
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
      else if (name == "--short-queries") c.short_queries = n;
      else if (name == "--short-rows") c.short_rows = n;
      else if (name == "--short-start-us") c.short_start_us = n;
      else if (name == "--short-period-us") c.short_period_us = n;
      else if (name == "--short-query-mib") c.short_query_mib = n;
      else throw std::runtime_error("unknown argument: " + name);
    }
  }
  if ((c.engine != "quixote" && c.engine != "tbb" && c.engine != "acero" && c.engine != "acero-page") ||
      (c.input != "memory" && c.input != "parquet") ||
      (c.mode != "project" && c.mode != "sum") || c.rows < 0 || c.null_every < 0 ||
      c.iterations <= 0 || c.cpu <= 0 || c.io <= 0 || c.contexts <= 0 ||
      c.clients <= 0 || c.clients > c.iterations || c.query_mib <= 0 || c.query_mib > 1024 ||
      c.short_queries < 0 || c.short_rows < 0 || c.short_start_us < 0 || c.short_period_us < 0 ||
      c.short_query_mib <= 0 || c.short_query_mib > 1024 ||
      (c.input == "parquet" && c.path.empty()) ||
      (c.engine == "acero-page" && (c.input != "parquet" || c.mode != "sum")))
    throw std::runtime_error("invalid workload configuration (page control requires file sum)");
  constexpr auto max = std::numeric_limits<int64_t>::max();
  if (c.short_queries > max - c.clients ||
      (c.short_queries > 1 && c.short_period_us > (max - c.short_start_us) / (c.short_queries - 1)))
    throw std::runtime_error("short arrival schedule overflows");
  if (!c.trace.empty() && ((c.engine == "acero" || c.engine == "acero-page") || !std::filesystem::path(c.trace).is_absolute() ||
                          std::filesystem::exists(c.trace)))
    throw std::runtime_error("trace requires Quixote and a new absolute output path");
  if (!c.cold_copy.empty() && (c.input != "parquet" || c.iterations != 1 || c.clients != 1))
    throw std::runtime_error("cold-copy requires Parquet, one iteration and one caller");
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
Result Acero(const std::shared_ptr<arrow::Table>& input, bool sum,
             arrow::MemoryPool* pool, arrow::internal::Executor* executor) {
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
  arrow::compute::ExecContext context(pool, executor);
  // Table-source ordering is preserved by the default collecting sink.
  return Take(DeclarationToTableAsync(Declaration::Sequence(std::move(nodes)), context).result());
}
#include "file_control.h"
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
#include "heap-profile.h"
int main(int argc, char** argv) {
  try {
    auto c = Parse(argc, argv);
    probe::Trace trace;
    probe::trace = &trace;
    probe::tbb = c.engine == "tbb";
    Check(arrow::compute::Initialize());
    auto input = Input(c);
    const auto rows = input->num_rows();
    const auto expected = Expected(*input, c);
    std::shared_ptr<arrow::Table> short_input;
    Cells short_expected;
    auto short_config = c;
    if (c.short_queries) {
      short_config.input = "memory";
      short_config.rows = c.short_rows;
      short_config.mode = "sum";
      short_input = Input(short_config);
      short_expected = Expected(*short_input, short_config);
    }
    // Copy after the oracle; keep it alive through runtime teardown on failure.
    std::optional<probe::io_cache::ColdCopy> cold_file;
    if (!c.cold_copy.empty()) {
      cold_file.emplace(c.path, c.cold_copy);
      c.path = cold_file->path();
    }
    const auto storage_start = probe::io_cache::StorageReadBytes();
    HeapAccounting heap(std::getenv("QUIXOTE_HEAP_PREFIX"));
    // Setup and complete correctness checks are outside the timed region.
    std::shared_ptr<qe::Runtime> runtime;
    std::unique_ptr<qe::Session> session;
    std::shared_ptr<arrow::internal::ThreadPool> executor, io_executor;
    arrow::ProxyMemoryPool pool(arrow::system_memory_pool());
    std::function<Result()> execute;
    if (c.engine == "quixote" || c.engine == "tbb") {
      qe::RuntimeOptions options{size_t(c.cpu), size_t(c.io), 1024ULL << 20};
      runtime = !c.trace.empty() ? qe::detail::RuntimeAccess::Make(options, probe::MakeExecutor)
          : c.engine == "tbb" ? qe::MakeTbbRuntime(options) : qe::Runtime::Make(options);
      session = std::make_unique<qe::Session>(runtime, uint64_t(c.query_mib) << 20);
      std::optional<qe::Table> table;
      if (c.input == "memory") table.emplace(Import(*input, c));
      execute = [&, table]() -> Result {
        auto query = table ? session->FromTable(*table) : c.trace.empty()
            ? qe::ScanParquet(*session, c.path) : probe::Scan(*session, c.path);
        query = query.Filter(qe::Col("x").Less(qe::Lit(int64_t{512})));
        auto expr = qe::Col("x").Add(qe::Col("y"));
        if (c.mode == "sum") expr = expr.Sum();
        return query.Select({expr.Alias("value")}).Collect({{}, size_t(c.contexts)});
      };
      if (c.input == "parquet") input.reset();
    } else {
      executor = Take(arrow::internal::ThreadPool::Make(c.cpu));
      if (c.input == "parquet") {
        io_executor = Take(arrow::internal::ThreadPool::Make(c.io));
        execute = [&]() -> Result { return FileAcero(c, &pool, executor.get(), io_executor.get()); };
        input.reset();
      } else {
        execute = [&, input]() -> Result {
          return Acero(input, c.mode == "sum", &pool, executor.get());
        };
      }
    }
    // Cold allocation measurement includes runtime and query construction.

    std::function<Result()> execute_short;
    if (c.short_queries) {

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

    }
    if (!c.trace.empty()) { probe::executor->Drain(); trace.Clear(); }
    std::vector<std::optional<Result>> results(c.clients);
    std::vector<std::vector<double>> latencies(c.clients);
    std::vector<std::exception_ptr> failures(c.clients);
    std::atomic<int64_t> long_remaining{c.clients};
    struct ShortSample {
      int64_t scheduled_us = 0;
      double submitted_s = 0, completed_s = 0;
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
    Clock::time_point start;
    try {
      if (c.clients > 1) {
        for (int64_t client = 0; client < c.clients; ++client) {
          callers.emplace_back([&, client] {
            ready.count_down();
            go.wait();
            if (!abort_start) run(client);
          });
        }
      }
      for (int64_t i = 0; i < c.short_queries; ++i) {
        short_samples[i].scheduled_us = c.short_start_us + i * c.short_period_us;
        short_callers.emplace_back([&, i] {
          ready.count_down();
          go.wait();
          if (abort_start) return;
          auto& sample = short_samples[i];
          try {
            std::this_thread::sleep_until(start + std::chrono::microseconds(sample.scheduled_us));
            sample.submitted_s = std::chrono::duration<double>(Clock::now() - start).count();
            sample.during_long = long_remaining.load() != 0;
            short_results[i].emplace(execute_short());
            sample.completed_s = std::chrono::duration<double>(Clock::now() - start).count();
          } catch (...) { short_failures[i] = std::current_exception(); }
        });
      }
      ready.wait();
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
    if (executor) executor->WaitForIdle();
    if (io_executor) { io_executor->WaitForIdle(); executor->WaitForIdle(); }
    const double elapsed = std::chrono::duration<double>(Clock::now() - start).count();
    const double cpu = Cpu() - cpu_start;
    profile.Stop();
    const auto storage_read_bytes = probe::io_cache::StorageReadBytes() - storage_start;
    heap.Dump("queries-complete");
    for (const auto& failure : failures) if (failure) std::rethrow_exception(failure);
    for (const auto& failure : short_failures) if (failure) std::rethrow_exception(failure);
    if (!c.trace.empty()) { probe::executor->Drain(); trace.Save(c.trace); }
    const auto stats = runtime ? runtime->stats() : qe::MemoryStats{};
    Validate(*results[0], expected);
    const auto& actual = expected;
    for (int64_t client = 1; client < c.clients; ++client) Validate(*results[client], expected);
    for (const auto& result : short_results) Validate(*result, short_expected);
    heap.Dump("validated-held");
    for (auto& result : results) result.reset();
    for (auto& result : short_results) result.reset();
    heap.Dump("released-results");
    execute = {};
    execute_short = {};
    session.reset();
    runtime.reset();
    executor.reset();
    io_executor.reset();
    heap.Dump("released-engine");
    heap.Stop();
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
      << ",\"long_elapsed_s\":" << long_elapsed << ",\"short_queries\":" << c.short_queries
      << ",\"short_rows\":" << c.short_rows << ",\"short_query_mib\":" << c.short_query_mib
      << ",\"short_start_us\":" << c.short_start_us << ",\"short_period_us\":" << c.short_period_us
      << ",\"short_verified\":" << short_results.size() << ",\"short_result_rows\":" << short_expected.size()
      << ",\"short_result_sum\":" << std::bit_cast<int64_t>(short_sum) << ",\"short_result_nulls\":" << short_nulls
      << ",\"short_submitted_during_long\":" << short_during_long
      << ",\"completed_queries\":" << completed << ",\"validated_clients\":" << results.size()
      << ",\"query_construction_timed\":true"
      << ",\"result_rows\":" << actual.size() << ",\"result_sum\":" << std::bit_cast<int64_t>(sum)
      << ",\"result_nulls\":" << nulls << ",\"held_bytes\":" << stats.held_bytes
      << ",\"input_cache\":\"" << (c.input == "memory" ? "memory" :
          c.cold_copy.empty() ? "warm" : "fresh-uncached-copy") << "\""
      << ",\"storage_read_bytes\":" << storage_read_bytes
      << ",\"working_bytes\":" << stats.working_live_bytes << ",\"metadata_bytes\":" << stats.metadata_logical_bytes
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
      std::cout << "{\"scheduled_us\":" << sample.scheduled_us << ",\"submitted_s\":" << sample.submitted_s
        << ",\"completed_s\":" << sample.completed_s << ",\"during_long\":"
        << (sample.during_long ? "true" : "false") << '}';
    }
    std::cout << "]}\n";
  } catch (const std::exception& error) {
    std::cerr << "query_probe: " << error.what() << '\n'; return 1;
  }
}
