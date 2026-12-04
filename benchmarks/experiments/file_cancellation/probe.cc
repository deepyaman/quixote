// SPDX-License-Identifier: MIT
#include "query_cancellation_internal.h"
#include "page_scan.h"
#include "io_cache.h"
#include "../read_advice/file.h"
#include <arrow/acero/exec_plan.h>
#include <arrow/acero/options.h>
#include <arrow/api.h>
#include <arrow/compute/initialize.h>
#include <arrow/io/file.h>
#include <arrow/util/cancel.h>
#include <arrow/util/thread_pool.h>
#include <parquet/file_reader.h>
#include <sys/resource.h>
#include <bit>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <numeric>

using Clock = std::chrono::steady_clock;
using arrow::acero::Declaration;
using Table = std::shared_ptr<arrow::Table>;
constexpr int64_t kStockReadAhead = 1048576;
void Check(const arrow::Status& status) {
  if (!status.ok()) throw std::runtime_error(status.ToString());
}
template<class T> T Take(arrow::Result<T> value) {
  Check(value.status()); return std::move(value).ValueUnsafe();
}
double Cpu() {
  rusage r{};
  if (getrusage(RUSAGE_SELF, &r)) throw std::runtime_error("getrusage failed");
  return r.ru_utime.tv_sec + r.ru_stime.tv_sec + (r.ru_utime.tv_usec + r.ru_stime.tv_usec) / 1e6;
}
struct Config {
  std::string path, source = "stock";
  std::optional<std::string> cold_copy;
  bool collect_only = false, delay_given = false;
  std::optional<bool> read_advice;
  std::size_t cpu = 5, io = 3, contexts = 8, iterations = 32, clients = 1;
  int64_t delay = 100;
};
Config Parse(int argc, char** argv) {
  Config c;
  for (int i = 1; i < argc; ++i) {
    const std::string arg(argv[i]);
    const auto split = arg.find('=');
    if (split == std::string::npos) throw std::runtime_error("expected --key=value");
    const auto key = arg.substr(0, split), value = arg.substr(split + 1);
    if (key == "--path") c.path = value;
    else if (key == "--source") c.source = value;
    else if (key == "--cold-copy") c.cold_copy = value;
    else if (key == "--collect-only") {
      if (value != "true" && value != "false") throw std::runtime_error("invalid collect-only value");
      c.collect_only = value == "true";
    }
    else if (key == "--read-advice") {
      if (value == "on") c.read_advice = true;
      else if (value == "off") c.read_advice = false;
      else if (value != "default") throw std::runtime_error("invalid read-advice mode");
    }
    else if (key == "--engine" && value == "acero") {}
    else if (key == "--input" && value == "parquet") {}
    else if (key == "--mode" && value == "sum") {}
    else {
      std::size_t used;
      const auto n = std::stoll(value, &used);
      if (used != value.size() || n < 0 || n > INT32_MAX)
        throw std::runtime_error("invalid numeric argument");
      if (key == "--cpu") c.cpu = n;
      else if (key == "--io") c.io = n;
      else if (key == "--contexts") c.contexts = n;
      else if (key == "--iterations") c.iterations = n;
      else if (key == "--clients") c.clients = n;
      else if (key == "--cancel-after-us") { c.delay = n; c.delay_given = true; }
      else throw std::runtime_error("unknown argument: " + key);
    }
  }
  if (c.path.empty() || (c.source != "stock" && c.source != "page") || !c.cpu || !c.io ||
      !c.contexts || !c.iterations || !c.clients || c.delay > 1000000)
    throw std::runtime_error("invalid file cancellation configuration");
  if ((c.collect_only && (c.iterations != 1 || c.clients != 1 || c.delay_given)) ||
      (c.cold_copy && (!c.collect_only || c.cold_copy->empty())))
    throw std::runtime_error("collection requires one iteration/caller and no cancellation; cold copy requires collection");
  if (c.read_advice && !c.collect_only)
    throw std::runtime_error("read-advice diagnostics require collect-only=true");
  return c;
}
std::pair<int64_t, std::optional<int64_t>> Oracle(const std::string& path) {
  auto file = Take(arrow::io::ReadableFile::Open(path));
  auto reader = Take(parquet::arrow::OpenFile(file, arrow::system_memory_pool()));
  auto table = Take(reader->ReadTable({0, 1}));
  if (table->schema()->field(0)->name() != "x" || table->schema()->field(1)->name() != "y" ||
      table->column(0)->type()->id() != arrow::Type::INT64 ||
      table->column(1)->type()->id() != arrow::Type::INT64)
    throw std::runtime_error("expected first two int64 columns x and y");
  uint64_t sum = 0, valid = 0;
  arrow::TableBatchReader batches(*table);
  while (auto batch = Take(batches.Next())) {
    const auto& x = static_cast<const arrow::Int64Array&>(*batch->column(0));
    const auto& y = static_cast<const arrow::Int64Array&>(*batch->column(1));
    for (int64_t row = 0; row < batch->num_rows(); ++row) {
      if (x.IsNull(row) || y.IsNull(row) || x.Value(row) >= 512) continue;
      sum += uint64_t(x.Value(row)) + uint64_t(y.Value(row)); ++valid;
    }
  }
  return {table->num_rows(), valid ? std::optional(std::bit_cast<int64_t>(sum)) : std::nullopt};
}
void Validate(const Table& table, std::optional<int64_t> expected) {
  Check(table->ValidateFull());
  if (table->num_columns() != 1 || table->num_rows() != 1)
    throw std::runtime_error("expected one scalar result");
  auto value = Take(table->column(0)->GetScalar(0));
  if (value->type->id() != arrow::Type::INT64 || value->is_valid != expected.has_value() ||
      (expected && static_cast<const arrow::Int64Scalar&>(*value).value != *expected))
    throw std::runtime_error("file sum differs from scalar oracle");
}
Declaration Plan(Declaration source, bool partial = false) {
  using namespace arrow::acero;
  using arrow::compute::call;
  using arrow::compute::field_ref;
  using arrow::compute::literal;
  std::vector<Declaration> nodes;
  nodes.push_back(std::move(source));
  if (!partial) {
    nodes.emplace_back("filter", FilterNodeOptions(call("less", {field_ref("x"), literal(int64_t{512})})));
    nodes.emplace_back("project", ProjectNodeOptions({call("add", {field_ref("x"), field_ref("y")})}, {"value"}));
  }
  nodes.emplace_back("aggregate", AggregateNodeOptions(
      {arrow::compute::Aggregate("sum", arrow::FieldRef("value"), "value")}));
  return Declaration::Sequence(std::move(nodes));
}
struct Run {
  std::unique_ptr<arrow::StopSource> stop;
  std::shared_ptr<arrow::acero::ExecPlan> plan;
  arrow::Future<Table> result;
};
void Start(Run& run, Declaration declaration, arrow::MemoryPool& pool,
           arrow::internal::ThreadPool& cpu) {
  using namespace arrow::acero;
  arrow::compute::ExecContext context(&pool, &cpu);
  QueryOptions options; options.memory_pool = &pool;
  run.plan = Take(ExecPlan::Make(options, context));
  auto output = std::make_shared<Table>();
  TableSinkNodeOptions sink(output.get()); sink.sequence_output = options.sequence_output;
  auto with_sink = Declaration::Sequence({std::move(declaration), {"table_sink", sink}});
  Take(with_sink.AddToPlan(run.plan.get())); Check(run.plan->Validate());
  run.plan->StartProducing();
  run.result = run.plan->finished().Then([plan = run.plan, output] { return *output; });
}
struct FileBackend {
  struct Settlement {
    int cpu_before, io_before, cpu_after, io_after;
    uint64_t begin, finished;
  };
  const Config& config;
  arrow::MemoryPool& pool;
  arrow::internal::ThreadPool& cpu;
  arrow::internal::ThreadPool& io;
  std::optional<int64_t> expected;
  Table small;
  std::vector<Run> runs;
  std::vector<Table> results;
  std::vector<Settlement> settlements;
  std::shared_ptr<probe::ReadAdviceCounts> advice = std::make_shared<probe::ReadAdviceCounts>();

  ~FileBackend() { Clear(); }
  void Drain() { cpu.WaitForIdle(); io.WaitForIdle(); cpu.WaitForIdle(); }
  void Clear() { Cancel(); Drain(); results.clear(); runs.clear(); Drain(); }
  void Prepare(std::size_t clients) { runs.resize(clients); results.resize(clients); }
  template<class Announce> bool Collect(std::size_t index, Announce announce) {
    auto& run = runs[index];
    run.stop = std::make_unique<arrow::StopSource>();
    std::shared_ptr<arrow::io::RandomAccessFile> input =
        Take(arrow::io::ReadableFile::Open(config.path, &pool));
    if (config.read_advice)
      input = std::make_shared<probe::ReadAdviceFile>(std::move(input), *config.read_advice, advice);
    parquet::ArrowReaderProperties properties;
    properties.set_use_threads(true); properties.set_pre_buffer(false);
    properties.set_batch_size(32768);
    const arrow::io::IOContext io_context(&pool, &io, run.stop->token());
    properties.set_io_context(io_context);
    parquet::arrow::FileReaderBuilder builder;
    Check(builder.Open(input, parquet::ReaderProperties(&pool)));
    builder.memory_pool(&pool)->properties(properties);
    std::shared_ptr<parquet::arrow::FileReader> reader = Take(builder.Build());
    auto metadata = reader->parquet_reader()->metadata();
    std::vector<int> groups(metadata->num_row_groups());
    std::iota(groups.begin(), groups.end(), 0);
    Declaration source;
    if (config.source == "stock") {
      std::shared_ptr<arrow::Schema> schema; Check(reader->GetSchema(&schema));
      auto generator = Take(reader->GetRecordBatchGenerator(reader, groups, {0, 1}, &cpu, kStockReadAhead));
      source = {"source", arrow::acero::SourceNodeOptions(
          arrow::schema({schema->field(0), schema->field(1)}),
          [generator = std::move(generator)]() mutable {
            return generator().Then([](const std::shared_ptr<arrow::RecordBatch>& batch)
                -> std::optional<arrow::compute::ExecBatch> {
              if (!batch) return std::nullopt;
              return arrow::compute::ExecBatch(*batch);
            });
          })};
    } else {
      std::vector<std::shared_ptr<parquet::arrow::FileReader>> readers{reader};
      for (std::size_t c = 1; c < config.contexts; ++c) {
        parquet::arrow::FileReaderBuilder next;
        Check(next.Open(input, parquet::ReaderProperties(&pool), metadata));
        next.memory_pool(&pool)->properties(properties);
        readers.push_back(Take(next.Build()));
      }
      std::vector<std::shared_ptr<research::PageScanCounters>> counters;
      for (std::size_t c = 0; c < config.contexts; ++c)
        counters.push_back(std::make_shared<research::PageScanCounters>());
      auto generator = Take(research::MakePageScan(std::move(readers), std::move(groups), &cpu,
          io_context, {}, research::PageMode::Borrowed, 512, std::move(counters)));
      source = {"source", arrow::acero::SourceNodeOptions(research::PagePartialSchema(), std::move(generator))};
    }
    Start(run, Plan(std::move(source), config.source == "page"), pool, cpu);
    announce();
    const auto& result = run.result.result();
    if (result.status().IsCancelled()) return true;
    Check(result.status()); results[index] = result.ValueUnsafe();
    return false;
  }
  void Cancel() {
    for (auto& run : runs) {
      if (run.stop) run.stop->RequestStop();
      if (run.plan) run.plan->StopProducing();
    }
  }
  void Validate(std::size_t index) { ::Validate(results[index], expected); }
  void Release() {
    Settlement s{cpu.GetNumTasks(), io.GetNumTasks(), 0, 0, probe::cohort::Now(), 0};
    // Generator/counter/reader owners survive every accepted nested callback.
    Drain(); results.clear(); runs.clear(); Drain();
    s.cpu_after = cpu.GetNumTasks(); s.io_after = io.GetNumTasks();
    s.finished = probe::cohort::Now(); settlements.push_back(s);
  }
  void Settle(probe::CancellationReport&, std::size_t) {
    if (pool.bytes_allocated()) throw std::runtime_error("file source retained execution buffers");
  }
  void Retry() {
    {
      arrow::compute::ExecContext context(&pool, &cpu);
      auto query = Plan({"table_source", arrow::acero::TableSourceNodeOptions(small, 32768)});
      auto table = Take(arrow::acero::DeclarationToTableAsync(std::move(query), context).result());
      ::Validate(table, int64_t{92});
    }
    Drain();
    if (pool.bytes_allocated()) throw std::runtime_error("independent retry retained buffers");
  }
  void Reuse() {
    Prepare(1);
    if (Collect(0, [] {})) throw std::runtime_error("unexpected cancellation during source reuse");
    Validate(0); Release();
    if (pool.bytes_allocated()) throw std::runtime_error("source reuse retained buffers");
    settlements.pop_back();  // The final reuse is checked outside cancelling cohorts.
  }
};
int main(int argc, char** argv) {
  try {
    auto c = Parse(argc, argv);
    Check(arrow::compute::Initialize());
    const auto [rows, expected] = Oracle(c.path);
    // The copy must survive both successful and exceptional source drains.
    std::unique_ptr<probe::io_cache::ColdCopy> cold_copy;
    arrow::Int64Builder x, y;
    Check(x.AppendValues({0,1,2,3,4,5,6,7})); Check(y.AppendValues({1,3,5,7,9,11,13,15}));
    auto small = arrow::Table::Make(arrow::schema({arrow::field("x", arrow::int64(), false),
        arrow::field("y", arrow::int64(), false)}), {Take(x.Finish()), Take(y.Finish())});
    arrow::ProxyMemoryPool pool(arrow::system_memory_pool());
    auto cpu = Take(arrow::internal::ThreadPool::Make(c.cpu));
    auto io = Take(arrow::internal::ThreadPool::Make(c.io));
    FileBackend backend{c, pool, *cpu, *io, expected, small, {}, {}, {}};
    try {
    backend.Reuse(); backend.Retry();
    if (c.collect_only) {
      const uint64_t input_bytes = std::filesystem::file_size(c.path);
      if (c.cold_copy) {
        cold_copy = std::make_unique<probe::io_cache::ColdCopy>(c.path, *c.cold_copy);
        c.path = cold_copy->path();
      }
      // Isolate measurement accounting from the oracle and preflight allocations.
      arrow::ProxyMemoryPool measured_pool(arrow::system_memory_pool());
      FileBackend measured{c, measured_pool, *cpu, *io, expected, small, {}, {}, {}};
      measured.Prepare(1);
      const auto storage_start = probe::io_cache::StorageReadBytes();
      const auto cpu_start = Cpu(); const auto start = Clock::now();
      if (measured.Collect(0, [] {})) throw std::runtime_error("collection unexpectedly cancelled");
      const auto elapsed = std::chrono::duration<double>(Clock::now() - start).count();
      const auto used_cpu = Cpu() - cpu_start;
      const auto storage_end = probe::io_cache::StorageReadBytes();
      measured.Drain();
      const auto settled_elapsed = std::chrono::duration<double>(Clock::now() - start).count();
      const auto settled_cpu = Cpu() - cpu_start;
      const auto storage_settled = probe::io_cache::StorageReadBytes();
      if (storage_end < storage_start || storage_settled < storage_end)
        throw std::runtime_error("storage-read counter went backwards");
      measured.Validate(0);
      const auto value = Take(measured.results[0]->column(0)->GetScalar(0));
      const auto sum = value->is_valid ? static_cast<const arrow::Int64Scalar&>(*value).value : 0;
      measured.Release();
      if (measured_pool.bytes_allocated()) throw std::runtime_error("collection retained source buffers");
      std::cout << std::setprecision(12) << "{\"engine\":\"acero\",\"input\":\"parquet\",\"mode\":\"sum\",\"source\":\""
        << c.source << "\",\"allocator\":\"system\",\"input_cache\":\""
        << (cold_copy ? "fresh-uncached-copy" : "warm") << "\",\"input_file_bytes\":" << input_bytes
        << ",\"storage_read_bytes\":" << storage_end - storage_start
        << ",\"storage_read_bytes_with_drain\":" << storage_settled - storage_start
        << ",\"elapsed_s\":" << elapsed << ",\"cpu_s\":" << used_cpu
        << ",\"settled_elapsed_s\":" << settled_elapsed << ",\"settled_cpu_s\":" << settled_cpu
        << ",\"cpu_threads\":" << c.cpu << ",\"io_threads\":" << c.io
        << ",\"contexts\":" << (c.source == "page" ? c.contexts : 0)
        << ",\"rows_to_readahead\":" << (c.source == "stock" ? kStockReadAhead : 0)
        << ",\"rows\":" << rows << ",\"iterations\":1,\"clients\":1,\"completed_queries\":1"
        << ",\"query_construction_timed\":true,\"completion_scope\":\"public_query_completion\""
        << ",\"result_rows\":1,\"result_sum\":" << sum << ",\"result_nulls\":" << !value->is_valid
        << ",\"read_advice_mode\":\"" << (c.read_advice ? (*c.read_advice ? "on" : "off") : "default") << '"'
        << ",\"read_advice_calls\":" << measured.advice->calls.load()
        << ",\"read_advice_ranges\":" << measured.advice->ranges.load()
        << ",\"read_advice_bytes\":" << measured.advice->bytes.load()
        << ",\"read_advice_forwarded\":" << measured.advice->forwarded.load()
        << ",\"read_advice_errors\":" << measured.advice->errors.load()
        << ",\"source_drained\":1,\"arrow_pool_bytes\":" << measured_pool.bytes_allocated()
        << ",\"arrow_pool_peak_bytes\":" << measured_pool.max_memory()
        << ",\"memory_accounting\":\"arrow_execution_pool_only\",\"held_bytes\":0,\"short_queries\":0}\n";
      return 0;
    }
    const auto cpu_start = Cpu(); const auto start = Clock::now();
    const auto report = probe::cohort::Measure(
        {c.iterations, c.clients, c.contexts, std::chrono::microseconds(c.delay)}, backend);
    const auto elapsed = std::chrono::duration<double>(Clock::now() - start).count();
    const auto used_cpu = Cpu() - cpu_start;
    std::cout << std::setprecision(12) << "{\"engine\":\"acero\",\"input\":\"parquet\",\"mode\":\"sum\",\"source\":\""
      << c.source << "\",\"allocator\":\"system\",\"cpu_threads\":" << c.cpu << ",\"io_threads\":" << c.io
      << ",\"rows_to_readahead\":" << (c.source == "stock" ? kStockReadAhead : 0)
      << ",\"contexts\":" << (c.source == "page" ? c.contexts : 0) << ",\"rows\":" << rows
      << ",\"iterations\":" << c.iterations << ",\"clients\":" << c.clients << ",\"cancel_after_us\":" << c.delay
      << ",\"query_mib\":0,\"runtime_mib\":0,\"query_prepared\":false,\"query_construction_timed\":true"
      << ",\"completion_scope\":\"public_query_completion\",\"release_scope\":\"accepted_source_work_and_output\""
      << ",\"memory_accounting\":\"arrow_execution_pool_only\",\"arrow_pool_bytes\":" << pool.bytes_allocated()
      << ",\"elapsed_s\":" << elapsed << ",\"long_elapsed_s\":" << elapsed << ",\"cpu_s\":" << used_cpu
      << ",\"attempted_queries\":" << report.samples.size() << ",\"cancelled_queries\":" << report.cancelled
      << ",\"completed_queries\":" << report.completed << ",\"unrelated_verified\":" << report.unrelated_verified
      << ",\"plan_reuse_verified\":1,\"session_reuse_verified\":0,\"source_drained\":1,\"reference_value\":";
    if (expected) std::cout << *expected; else std::cout << "null";
    std::cout << ",\"short_samples\":[],\"cancel_samples\":[";
    for (std::size_t i = 0; i < report.samples.size(); ++i) {
      const auto& s = report.samples[i]; if (i) std::cout << ',';
      std::cout << "{\"index\":" << s.index << ",\"issue_ns\":" << s.issue_ns
        << ",\"scheduled_ns\":" << s.scheduled_ns << ",\"request_begin_ns\":" << s.request_begin_ns
        << ",\"request_return_ns\":" << s.request_return_ns << ",\"observed_ns\":" << s.observed_ns
        << ",\"released_ns\":" << s.released_ns << ",\"outcome\":\""
        << (s.cancelled ? "cancelled" : "completed") << "\"}";
    }
    std::cout << "],\"source_settlements\":[";
    for (std::size_t i = 0; i < backend.settlements.size(); ++i) {
      const auto& s = backend.settlements[i]; if (i) std::cout << ',';
      std::cout << "{\"cpu_pending_before\":" << s.cpu_before << ",\"io_pending_before\":" << s.io_before
        << ",\"cpu_pending_after\":" << s.cpu_after << ",\"io_pending_after\":" << s.io_after
        << ",\"begin_ns\":" << s.begin << ",\"finished_ns\":" << s.finished << '}';
    }
    std::cout << "]}\n";
    return 0;
    } catch (...) {
      const auto first = std::current_exception();
      backend.Clear();
      std::cerr << "failed_source_cleanup: cpu_pending=" << cpu->GetNumTasks()
        << " io_pending=" << io->GetNumTasks() << " arrow_pool_bytes=" << pool.bytes_allocated() << '\n';
      std::rethrow_exception(first);
    }
  } catch (const std::exception& e) { std::cerr << "file_cancel_probe: " << e.what() << '\n'; return 1; }
}
