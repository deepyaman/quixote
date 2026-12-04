// SPDX-License-Identifier: MIT
#include <arrow/api.h>
#include <arrow/acero/exec_plan.h>
#include <arrow/acero/options.h>
#include <arrow/compute/initialize.h>
#include <arrow/io/file.h>
#include <arrow/util/thread_pool.h>
#include <parquet/arrow/reader.h>
#include <parquet/arrow/writer.h>
#include <parquet/column_page.h>
#include <parquet/column_reader.h>
#include <parquet/file_reader.h>
#include <quixote/arrow.h>
#include <quixote/parquet.h>
#include <quixote/tbb.h>
#include "task_trace.h"
#ifdef QUIXOTE_TASK_TRACE
#include "native_thread_id.h"
#endif
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <dlfcn.h>
#include <filesystem>
#include <functional>
#include <iomanip>
#include <iostream>
#include <limits>
#include <sys/resource.h>
#include <thread>
#include <latch>
#include <optional>
#include <string_view>
#include <unistd.h>

namespace qe = quixote;
using Clock = std::chrono::steady_clock;
template<class T> T Take(arrow::Result<T> result) {
  if (!result.ok()) throw std::runtime_error(result.status().ToString());
  return std::move(result).ValueUnsafe();
}
void Check(arrow::Status status) { if (!status.ok()) throw std::runtime_error(status.ToString()); }
double Cpu() {
  rusage r{};
  if (getrusage(RUSAGE_SELF, &r)) throw std::runtime_error("getrusage failed");
  return r.ru_utime.tv_sec + r.ru_stime.tv_sec + (r.ru_utime.tv_usec + r.ru_stime.tv_usec) / 1e6;
}
std::shared_ptr<arrow::Table> InputTable(uint64_t rows, bool nullable) {
  arrow::Int64Builder x, y;
  Check(x.Reserve(rows)); Check(y.Reserve(rows));
  for (uint64_t r = 0; r < rows; ++r) {
    x.UnsafeAppend(r);
    if (nullable && r % 7 == 0) y.UnsafeAppendNull(); else y.UnsafeAppend((r * 17) % 65536 - 30000);
  }
  return arrow::Table::Make(arrow::schema({arrow::field("x", arrow::int64(), false),
      arrow::field("y", arrow::int64(), nullable)}), {Take(x.Finish()), Take(y.Finish())});
}
void CheckShortArray(const arrow::Array& output) {
  if (output.type_id() != arrow::Type::INT64 || output.length() != 1)
    throw std::runtime_error("short query returned wrong value type or length");
  const auto& values = static_cast<const arrow::Int64Array&>(output);
  if (values.IsNull(0) || values.Value(0) != 2016)
    throw std::runtime_error("short result differs from literal expected sum 2016");
}
int ShortMain(int argc, char** argv) {
  if (argc != 6) throw std::runtime_error("expected short ENGINE ITERATIONS WORKERS NULLABLE");
  const auto number = [](std::string_view text) {
    uint64_t value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size())
      throw std::runtime_error("invalid short probe number");
    return value;
  };
  const std::string engine(argv[2]);
  const auto iterations = number(argv[3]), workers = number(argv[4]), nullable = number(argv[5]);
  const bool reference = engine == "acero";
  if ((!reference && engine != "plain" && engine != "tbb") || !iterations || !workers ||
      workers > std::numeric_limits<int>::max() || nullable > 1)
    throw std::runtime_error("invalid short probe arguments");
  auto input = InputTable(64, nullable != 0);
  arrow::ProxyMemoryPool pool(arrow::system_memory_pool());
  std::shared_ptr<qe::Runtime> runtime;
  std::unique_ptr<qe::Session> session;
  std::optional<qe::Query> query;
  std::optional<arrow::acero::Declaration> plan;
  if (reference) {
    Check(arrow::compute::Initialize());
    Check(arrow::SetCpuThreadPoolCapacity(static_cast<int>(workers)));
    using namespace arrow::acero;
    plan.emplace(Declaration::Sequence({
        {"table_source", TableSourceNodeOptions(input, 64)},
        {"aggregate", AggregateNodeOptions({arrow::compute::Aggregate("sum", arrow::FieldRef("x"), "total")})}}));
  } else {
    const qe::RuntimeOptions options{static_cast<std::size_t>(workers), 1, 256 << 20};
    runtime = engine == "tbb" ? qe::MakeTbbRuntime(options) : qe::Runtime::Make(options);
    session = std::make_unique<qe::Session>(runtime, 64 << 20);
    qe::Schema schema{{{"x", qe::Type::Int64, false, {}}, {"y", qe::Type::Int64, nullable != 0, {}}}, {}};
    auto batch = qe::FromArrow(arrow::RecordBatch::Make(input->schema(), 64,
        {input->column(0)->chunk(0), input->column(1)->chunk(0)}));
    query.emplace(session->FromTable(qe::Table::FromBatches(schema, {batch}))
        .Select({qe::Col("x").Sum().Alias("total")}));
  }
  constexpr uint64_t window = 128;
  std::vector<qe::Table> results;
  std::vector<std::shared_ptr<arrow::Table>> arrow_results;
  if (reference) arrow_results.reserve(window); else results.reserve(window);
  const auto run = [&] {
    if (reference) {
      arrow::compute::ExecContext context(&pool, arrow::internal::GetCpuThreadPool());
      arrow_results.push_back(Take(arrow::acero::DeclarationToTableAsync(*plan, context).result()));
    } else results.push_back(query->Collect({.memory_limit=1<<20, .max_contexts=1}));
  };
  const auto validate = [&] {
    for (const auto& table : results) {
      if (table.batches().size() != 1) throw std::runtime_error("short query returned wrong batch count");
      auto batch = qe::ToArrow(table.batches()[0]);
      if (batch->num_rows() != 1 || batch->num_columns() != 1)
        throw std::runtime_error("short query returned wrong table shape");
      CheckShortArray(*batch->column(0));
    }
    for (const auto& table : arrow_results) {
      if (table->num_rows() != 1 || table->num_columns() != 1 || table->column(0)->num_chunks() != 1)
        throw std::runtime_error("short query returned wrong table shape");
      CheckShortArray(*table->column(0)->chunk(0));
    }
    const auto verified = results.size() + arrow_results.size();
    results.clear(); arrow_results.clear();
    return verified;
  };
  run(); validate();
  struct ProfileStop {
    void (*stop)() = nullptr;
    ~ProfileStop() { if (stop) stop(); }
  } profile;
  if (const auto* path = std::getenv("QUIXOTE_SHORT_PROFILE")) {
    const auto start = reinterpret_cast<int (*)(const char*)>(dlsym(RTLD_DEFAULT, "ProfilerStart"));
    const auto stop = reinterpret_cast<void (*)()>(dlsym(RTLD_DEFAULT, "ProfilerStop"));
    if (!start || !stop || !std::filesystem::path(path).is_absolute() ||
        std::filesystem::exists(path) || !start(path)) throw std::runtime_error("cannot start short profile");
    profile.stop = stop;
  }
  uint64_t verified = 0;
  double wall = 0, cpu = 0;
  const double outer_cpu_begin = Cpu(); const auto outer_begin = Clock::now();
  while (verified < iterations) {
    const auto count = std::min(window, iterations - verified);
    const double cpu_begin = Cpu(); const auto begin = Clock::now();
    for (uint64_t i = 0; i < count; ++i) run();
    wall += std::chrono::duration<double>(Clock::now() - begin).count(); cpu += Cpu() - cpu_begin;
    verified += validate();
  }
  const double outer_wall = std::chrono::duration<double>(Clock::now() - outer_begin).count();
  const double outer_cpu = Cpu() - outer_cpu_begin;
  if (profile.stop) { profile.stop(); profile.stop = nullptr; }
  const auto stats = runtime ? runtime->stats() : qe::MemoryStats{};
  if (stats.working_live_bytes || stats.active_reserved_bytes || stats.held_bytes)
    throw std::runtime_error("short probe retained query resources");
  std::cout << std::setprecision(12) << "{\"mode\":\"prepared-short\",\"engine\":\"" << engine
      << "\",\"rows\":64,\"iterations\":" << iterations << ",\"workers\":" << workers
      << ",\"nullable\":" << nullable << ",\"retention_window\":" << window << ",\"warmup_queries\":1"
      << ",\"verified\":" << verified << ",\"result_sum\":2016,\"wall_s\":" << wall << ",\"cpu_s\":" << cpu
      << ",\"outer_wall_s\":" << outer_wall << ",\"outer_cpu_s\":" << outer_cpu
      << ",\"working_bytes\":" << stats.working_live_bytes << ",\"reserved_bytes\":" << stats.active_reserved_bytes
      << ",\"held_bytes\":" << stats.held_bytes << "}\n";
  return 0;
}
int main(int argc, char** argv) {
  try {
    if (argc > 1 && std::string_view(argv[1]) == "short") return ShortMain(argc, argv);
    QUIXOTE_TRACE(
      const auto* trace_directory = std::getenv("QUIXOTE_TASK_TRACE_DIR");
      qe::detail::task_trace::Recorder recorder(trace_directory ? trace_directory : "", 8 * 1024 * 1024);
    )
    if (argc != 9) throw std::runtime_error("expected ENGINE ROWS WORKERS ITERATIONS NULLABLE CODEC DIRECTORY CONTEXTS");
    const std::string engine(argv[1]), codec(argv[6]);
    const auto rows = std::stoull(argv[2]), workers = std::stoull(argv[3]), iterations = std::stoull(argv[4]);
    const auto contexts = std::stoull(argv[8]);
    const bool nullable = std::stoi(argv[5]) != 0;
    const bool reference = engine == "arrow-batch" || engine == "arrow-batch-delta";
    const bool delta = engine == "arrow-batch-delta";
    QUIXOTE_TRACE(if (reference && recorder.enabled())
      throw std::runtime_error("task recording requires a Quixote backend");)
    if ((engine != "plain" && engine != "tbb" && !reference) ||
        (codec != "zstd" && codec != "uncompressed") || !workers || !iterations || rows < 64 || rows > INT32_MAX || !contexts)
      throw std::runtime_error("invalid writer probe arguments");
    const auto* background = std::getenv("QUIXOTE_WRITER_BACKGROUND");
    if (background && std::string_view(background) != "0" && std::string_view(background) != "1")
      throw std::runtime_error("invalid QUIXOTE_WRITER_BACKGROUND");
    const uint64_t actual_iterations = background && std::string_view(background) == "0" ? 0 : iterations;
    std::string temporary = (std::filesystem::path(argv[7]) / "writer-XXXXXX").string();
    if (!mkdtemp(temporary.data())) throw std::runtime_error("cannot create probe directory");
    struct Cleanup { std::string path; ~Cleanup() { std::filesystem::remove_all(path); } } cleanup{temporary};
    const auto path = temporary + "/output.parquet";
    auto input = InputTable(rows, nullable);
    qe::Schema schema{{{"x", qe::Type::Int64, false, {}}, {"y", qe::Type::Int64, nullable, {}}}, {}};
    std::optional<qe::Table> native;
    if (!reference) {
      arrow::TableBatchReader batches(*input); batches.set_chunksize(32768);
      std::vector<qe::Batch> native_batches;
      while (auto batch = Take(batches.Next())) native_batches.push_back(qe::FromArrow(batch));
      native.emplace(qe::Table::FromBatches(schema, std::move(native_batches)));
    }
    std::shared_ptr<qe::Runtime> runtime;
    std::unique_ptr<qe::Session> session;
    arrow::ProxyMemoryPool pool(arrow::system_memory_pool());
    std::function<void()> write;
    if (reference) {
      Check(arrow::compute::Initialize());
      Check(arrow::SetCpuThreadPoolCapacity(workers));
      parquet::WriterProperties::Builder builder;
      builder.memory_pool(&pool)
          ->disable_dictionary()->disable_statistics()->data_page_version(parquet::ParquetDataPageVersion::V2)
          ->compression(codec == "zstd" ? parquet::Compression::ZSTD : parquet::Compression::UNCOMPRESSED)
          ->write_batch_size(8192)->max_rows_per_page(8192)->data_pagesize(1 << 20)->max_row_group_length(131072);
      if (codec == "zstd") builder.compression_level(1);
      if (delta) builder.encoding(parquet::Encoding::DELTA_BINARY_PACKED);
      auto properties = builder.build();
      auto arrow_properties = parquet::ArrowWriterProperties::Builder()
          .set_use_threads(workers > 1)->set_executor(arrow::internal::GetCpuThreadPool())->build();
      write = [&, properties, arrow_properties] {
        auto output = Take(arrow::io::FileOutputStream::Open(path + ".tmp"));
        auto writer = Take(parquet::arrow::FileWriter::Open(*input->schema(), &pool, output, properties, arrow_properties));
        arrow::TableBatchReader reader(*input); reader.set_chunksize(32768);
        while (auto batch = Take(reader.Next())) Check(writer->WriteRecordBatch(*batch));
        Check(writer->Close());
        Check(output->Close());
        std::filesystem::rename(path + ".tmp", path);
      };
    } else {
      runtime = engine == "tbb" ? qe::MakeTbbRuntime({workers, 1, 256 << 20}) : qe::Runtime::Make({workers, 1, 256 << 20});
      session = std::make_unique<qe::Session>(runtime, 64 << 20);
      auto query = session->FromTable(*native);
      write = [&, query] {
        qe::WriteParquet(query, path, {.compression=codec == "zstd" ? qe::ParquetCompression::Zstd : qe::ParquetCompression::Uncompressed,
            .row_group_rows=131072, .page_rows=8192, .overwrite=true}, {.max_contexts=contexts});
      };
    }
    uint64_t plain_pages = 0, delta_pages = 0;
    auto validate = [&] {
      auto reader = Take(parquet::arrow::OpenFile(Take(arrow::io::ReadableFile::Open(path)), arrow::default_memory_pool()));
      auto output = Take(reader->ReadTable());
      if (!output->Equals(*input)) throw std::runtime_error("written file differs from input schema/values/nulls");
      plain_pages = delta_pages = 0;
      auto file = parquet::ParquetFileReader::OpenFile(path);
      for (int g = 0; g < file->metadata()->num_row_groups(); ++g) {
        for (int c = 0; c < file->metadata()->num_columns(); ++c) {
          auto pages = file->RowGroup(g)->GetColumnPageReader(c);
          while (auto page = pages->NextPage()) {
            if (page->type() != parquet::PageType::DATA_PAGE_V2)
              throw std::runtime_error("writer probe requires V2 data pages");
            const auto encoding = static_cast<const parquet::DataPageV2&>(*page).encoding();
            if (encoding == parquet::Encoding::PLAIN) ++plain_pages;
            else if (encoding == parquet::Encoding::DELTA_BINARY_PACKED) ++delta_pages;
            else throw std::runtime_error("writer probe found an unexpected encoding");
          }
        }
      }
      if (reference && (delta ? plain_pages != 0 : delta_pages != 0))
        throw std::runtime_error("reference page encoding differs from requested encoding");
    };
    write(); validate();
    std::atomic<uint64_t> sampled_peak{0};
    std::jthread sampler([&](std::stop_token stop) {
      while (!stop.stop_requested()) {
        if (runtime) sampled_peak.store(std::max(sampled_peak.load(), runtime->stats().working_live_bytes));
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
    });
    std::optional<qe::Query> short_query;
    std::optional<arrow::acero::Declaration> short_plan;
    if (reference) {
      using namespace arrow::acero;
      short_plan.emplace(Declaration::Sequence({
          {"table_source", TableSourceNodeOptions(input->Slice(0, 64), 64)},
          {"aggregate", AggregateNodeOptions({arrow::compute::Aggregate("sum", arrow::FieldRef("x"), "total")})}}));
    } else {
      auto short_batch = qe::FromArrow(arrow::RecordBatch::Make(input->schema(), 64,
          {input->column(0)->chunk(0)->Slice(0, 64), input->column(1)->chunk(0)->Slice(0, 64)}));
      short_query.emplace(session->FromTable(qe::Table::FromBatches(schema, {short_batch}))
          .Select({qe::Col("x").Sum().Alias("total")}));
    }
    struct Sample {
      double submitted=0, completed=0; bool during=false;
      QUIXOTE_TRACE(uint64_t thread_id=0, clock_sync_begin_ns=0, clock_sync_end_ns=0;)
    };
    constexpr size_t count=128;
    std::vector<Sample> samples(count);
    std::vector<std::optional<qe::Table>> results(reference ? 0 : count);
    std::vector<std::shared_ptr<arrow::Table>> arrow_results(reference ? count : 0);
    std::vector<std::exception_ptr> failures(count);
    std::atomic<bool> long_running{actual_iterations != 0};
    std::latch ready(count), go(1);
    bool abort=false;
    Clock::time_point before;
    std::vector<std::jthread> callers;
    try {
      for(size_t i=0; i<count; ++i) callers.emplace_back([&,i] {
        QUIXOTE_TRACE(
          samples[i].thread_id=qe::detail::NativeThreadID();
          qe::detail::task_trace::RegisterThread();
        )
        ready.count_down(); go.wait(); if(abort) return;
        try {
          QUIXOTE_TRACE(
            // Bind the native syscall clock outside the short query's timer.
            rusage anchor{};
            samples[i].clock_sync_begin_ns=qe::detail::task_trace::Now();
            const int anchor_status=getrusage(RUSAGE_SELF, &anchor);
            samples[i].clock_sync_end_ns=qe::detail::task_trace::Now();
            if(anchor_status) throw std::runtime_error("caller clock anchor failed");
          )
          std::this_thread::sleep_until(before + std::chrono::microseconds(100000 + i*2000));
          samples[i].submitted=std::chrono::duration<double>(Clock::now()-before).count();
          samples[i].during=long_running.load();
          {
            QUIXOTE_TRACE(qe::detail::task_trace::CallerScope caller(true, i);)
            if (reference) {
              arrow::compute::ExecContext context(&pool, arrow::internal::GetCpuThreadPool());
              arrow_results[i] = Take(arrow::acero::DeclarationToTableAsync(*short_plan, context).result());
            } else {
              results[i].emplace(short_query->Collect({.memory_limit=1<<20,.max_contexts=1}));
            }
          }
          samples[i].completed=std::chrono::duration<double>(Clock::now()-before).count();
        } catch(...) { failures[i]=std::current_exception(); }
      });
    } catch(...) { abort=true; go.count_down(); throw; }
    ready.wait();
    QUIXOTE_TRACE(recorder.Start();)
    const double before_cpu=Cpu(); before=Clock::now(); go.count_down();
    std::exception_ptr write_error;
    try {
      for (uint64_t i = 0; i < actual_iterations; ++i) {
        QUIXOTE_TRACE(qe::detail::task_trace::CallerScope caller(false, i);)
        write();
      }
    }
    catch(...) { write_error=std::current_exception(); }
    const double long_wall=std::chrono::duration<double>(Clock::now()-before).count();
    long_running=false;
    for(auto& caller:callers) caller.join();
    const double wall=std::chrono::duration<double>(Clock::now()-before).count(), cpu=Cpu()-before_cpu;
    if(write_error) std::rethrow_exception(write_error);
    for(size_t i=0;i<count;++i) {
      if(failures[i]) std::rethrow_exception(failures[i]);
      std::shared_ptr<arrow::Array> output;
      if (reference) {
        if (arrow_results[i]->num_rows() != 1 || arrow_results[i]->num_columns() != 1 || arrow_results[i]->column(0)->num_chunks() != 1)
          throw std::runtime_error("short query returned wrong table shape");
        output = arrow_results[i]->column(0)->chunk(0);
      } else {
        if(results[i]->batches().size()!=1) throw std::runtime_error("short query returned wrong batch count");
        auto batch=qe::ToArrow(results[i]->batches()[0]);
        if (batch->num_rows() != 1 || batch->num_columns() != 1)
          throw std::runtime_error("short query returned wrong table shape");
        output = batch->column(0);
      }
      CheckShortArray(*output);
    }
    results.clear();
    arrow_results.clear();
    sampler.request_stop(); sampler.join();
    validate();
    rusage usage{}; getrusage(RUSAGE_SELF, &usage);
    if (runtime && (runtime->stats().working_live_bytes || runtime->stats().active_reserved_bytes || runtime->stats().held_bytes))
      throw std::runtime_error("writer retained query resources");
    QUIXOTE_TRACE(if (recorder.enabled()) { runtime->Close(); recorder.Save(); })
    std::cout << std::setprecision(12) << "{\"engine\":\"" << engine << "\",\"rows\":" << rows
        << ",\"workers\":" << workers << ",\"iterations\":" << actual_iterations
        << ",\"requested_iterations\":" << iterations << ",\"warmup_writes\":1,\"nullable\":" << nullable
        << ",\"codec\":\"" << codec << "\",\"wall_s\":" << wall << ",\"cpu_s\":" << cpu
        << ",\"file_bytes\":" << std::filesystem::file_size(path) << ",\"sampled_working_peak\":" << sampled_peak
        << ",\"plain_pages\":" << plain_pages << ",\"delta_pages\":" << delta_pages
        << ",\"short_verified\":" << count << ",\"short_result_sum\":2016"
        << ",\"arrow_pool_peak\":" << pool.max_memory() << ",\"process_peak_rss_kib\":" << usage.ru_maxrss
        << ",\"contexts\":" << contexts << ",\"long_wall_s\":" << long_wall << ",\"short_samples\":[";
    for(size_t i=0;i<count;++i) {
      if(i) std::cout << ',';
      std::cout << "{\"scheduled_us\":" << (100000+i*2000) << ",\"submitted_s\":" << samples[i].submitted
          << ",\"completed_s\":" << samples[i].completed << ",\"during_long\":" << samples[i].during;
      QUIXOTE_TRACE(std::cout << ",\"thread_id\":" << samples[i].thread_id
          << ",\"clock_sync_begin_ns\":" << samples[i].clock_sync_begin_ns
          << ",\"clock_sync_end_ns\":" << samples[i].clock_sync_end_ns;)
      std::cout << '}';
    }
    std::cout << "]}\n";
  } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
