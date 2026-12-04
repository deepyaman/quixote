// SPDX-License-Identifier: MIT
#include <arrow/api.h>
#include <arrow/io/file.h>
#include <arrow/util/thread_pool.h>
#include <parquet/arrow/reader.h>
#include <parquet/arrow/writer.h>
#include <quixote/arrow.h>
#include <quixote/parquet.h>
#include <quixote/tbb.h>
#include "task_trace.h"
#ifdef QUIXOTE_TASK_TRACE
#include "native_thread_id.h"
#endif
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <dlfcn.h>
#include <filesystem>
#include <functional>
#include <iomanip>
#include <iostream>
#include <sys/resource.h>
#include <thread>
#include <latch>
#include <optional>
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
int main(int argc, char** argv) {
  try {
    QUIXOTE_TRACE(
      const auto* directory = std::getenv("QUIXOTE_TASK_TRACE_DIR");
      qe::detail::task_trace::Recorder recorder(directory ? directory : "", 8 * 1024 * 1024);
    )
    if (argc != 9) throw std::runtime_error("expected ENGINE ROWS WORKERS ITERATIONS NULLABLE CODEC DIRECTORY CONTEXTS");
    const std::string engine(argv[1]), codec(argv[6]);
    const auto rows = std::stoull(argv[2]), workers = std::stoull(argv[3]), iterations = std::stoull(argv[4]);
    const auto contexts = std::stoull(argv[8]);
    const bool nullable = std::stoi(argv[5]) != 0;
    if ((engine != "plain" && engine != "tbb" && engine != "arrow" && engine != "arrow-batch") ||
        (codec != "zstd" && codec != "uncompressed") || !workers || !iterations || rows < 64 || rows > INT32_MAX || !contexts || (engine != "plain" && engine != "tbb"))
      throw std::runtime_error("invalid writer probe arguments");
    std::string temporary = (std::filesystem::path(argv[7]) / "writer-XXXXXX").string();
    if (!mkdtemp(temporary.data())) throw std::runtime_error("cannot create probe directory");
    struct Cleanup { std::string path; ~Cleanup() { std::filesystem::remove_all(path); } } cleanup{temporary};
    const auto path = temporary + "/output.parquet";
    arrow::Int64Builder x, y;
    Check(x.Reserve(rows)); Check(y.Reserve(rows));
    for (uint64_t r = 0; r < rows; ++r) {
      x.UnsafeAppend(r);
      if (nullable && r % 7 == 0) y.UnsafeAppendNull(); else y.UnsafeAppend((r * 17) % 65536 - 30000);
    }
    auto input = arrow::Table::Make(arrow::schema({arrow::field("x", arrow::int64(), false),
        arrow::field("y", arrow::int64(), nullable)}), {Take(x.Finish()), Take(y.Finish())});
    arrow::TableBatchReader batches(*input); batches.set_chunksize(32768);
    std::vector<qe::Batch> native_batches;
    while (auto batch = Take(batches.Next())) native_batches.push_back(qe::FromArrow(batch));
    qe::Schema schema{{{"x", qe::Type::Int64, false, {}}, {"y", qe::Type::Int64, nullable, {}}}, {}};
    auto native = qe::Table::FromBatches(schema, std::move(native_batches));
    std::shared_ptr<qe::Runtime> runtime;
    std::unique_ptr<qe::Session> session;
    arrow::ProxyMemoryPool pool(arrow::system_memory_pool());
    std::function<void()> write;
    if (engine == "arrow" || engine == "arrow-batch") {
      Check(arrow::SetCpuThreadPoolCapacity(workers));
      parquet::WriterProperties::Builder builder;
      builder.memory_pool(&pool)
          ->disable_dictionary()->disable_statistics()->data_page_version(parquet::ParquetDataPageVersion::V2)
          ->compression(codec == "zstd" ? parquet::Compression::ZSTD : parquet::Compression::UNCOMPRESSED)
          ->write_batch_size(8192)->max_rows_per_page(8192)->data_pagesize(1 << 20)->max_row_group_length(131072);
      if (codec == "zstd") builder.compression_level(1);
      auto properties = builder.build();
      auto arrow_properties = parquet::ArrowWriterProperties::Builder().set_use_threads(workers > 1)->build();
      write = [&, properties, arrow_properties] {
        auto output = Take(arrow::io::FileOutputStream::Open(path + ".tmp"));
        if (engine == "arrow-batch") {
          auto writer = Take(parquet::arrow::FileWriter::Open(*input->schema(), &pool, output, properties, arrow_properties));
          arrow::TableBatchReader reader(*input); reader.set_chunksize(32768);
          while (auto batch = Take(reader.Next())) Check(writer->WriteRecordBatch(*batch));
          Check(writer->Close());
        } else Check(parquet::arrow::WriteTable(*input, &pool, output, 131072, properties, arrow_properties));
        Check(output->Close());
        std::filesystem::rename(path + ".tmp", path);
      };
    } else {
      runtime = engine == "tbb" ? qe::MakeTbbRuntime({workers, 1, 256 << 20}) : qe::Runtime::Make({workers, 1, 256 << 20});
      session = std::make_unique<qe::Session>(runtime, 64 << 20);
      auto query = session->FromTable(native);
      write = [&, query] {
        qe::WriteParquet(query, path, {.compression=codec == "zstd" ? qe::ParquetCompression::Zstd : qe::ParquetCompression::Uncompressed,
            .row_group_rows=131072, .page_rows=8192, .overwrite=true}, {.max_contexts=contexts});
      };
    }
    auto validate = [&] {
      auto reader = Take(parquet::arrow::OpenFile(Take(arrow::io::ReadableFile::Open(path)), arrow::default_memory_pool()));
      auto output = Take(reader->ReadTable());
      if (!output->Equals(*input)) throw std::runtime_error("written file differs from input schema/values/nulls");
    };
    write(); validate();
    std::atomic<uint64_t> sampled_peak{0};
    std::jthread sampler([&](std::stop_token stop) {
      while (!stop.stop_requested()) {
        if (runtime) sampled_peak.store(std::max(sampled_peak.load(), runtime->stats().working_live_bytes));
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
    });
    auto short_batch = qe::FromArrow(arrow::RecordBatch::Make(input->schema(), 64,
        {input->column(0)->chunk(0)->Slice(0, 64), input->column(1)->chunk(0)->Slice(0, 64)}));
    auto short_query = session->FromTable(qe::Table::FromBatches(schema, {short_batch}))
        .Select({qe::Col("x").Sum().Alias("total")});
    struct Sample {
      double submitted=0, completed=0; bool during=false;
      QUIXOTE_TRACE(uint64_t thread_id=0;)
    };
    constexpr size_t count=128;
    std::vector<Sample> samples(count);
    std::vector<std::optional<qe::Table>> results(count);
    std::vector<std::exception_ptr> failures(count);
    std::atomic<bool> long_running{true};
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
          std::this_thread::sleep_until(before + std::chrono::microseconds(100000 + i*2000));
          samples[i].submitted=std::chrono::duration<double>(Clock::now()-before).count();
          samples[i].during=long_running.load();
          {
            QUIXOTE_TRACE(qe::detail::task_trace::CallerScope caller(true, i);)
            results[i].emplace(short_query.Collect({.memory_limit=1<<20,.max_contexts=1}));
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
      for (uint64_t i = 0; i < iterations; ++i) {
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
      if(results[i]->batches().size()!=1) throw std::runtime_error("short query returned wrong batch count");
      auto output=qe::ToArrow(results[i]->batches()[0]);
      auto values=std::static_pointer_cast<arrow::Int64Array>(output->column(0));
      if(output->num_rows()!=1 || values->IsNull(0) || values->Value(0)!=2016)
        throw std::runtime_error("short result differs from literal expected sum 2016");
    }
    results.clear();
    sampler.request_stop(); sampler.join();
    validate();
    rusage usage{}; getrusage(RUSAGE_SELF, &usage);
    if (runtime && (runtime->stats().working_live_bytes || runtime->stats().active_reserved_bytes || runtime->stats().held_bytes))
      throw std::runtime_error("writer retained query resources");
    QUIXOTE_TRACE(if (recorder.enabled()) { runtime->Close(); recorder.Save(); })
    std::cout << std::setprecision(12) << "{\"engine\":\"" << engine << "\",\"rows\":" << rows
        << ",\"workers\":" << workers << ",\"iterations\":" << iterations << ",\"nullable\":" << nullable
        << ",\"codec\":\"" << codec << "\",\"wall_s\":" << wall << ",\"cpu_s\":" << cpu
        << ",\"file_bytes\":" << std::filesystem::file_size(path) << ",\"sampled_working_peak\":" << sampled_peak
        << ",\"arrow_pool_peak\":" << pool.max_memory() << ",\"process_peak_rss_kib\":" << usage.ru_maxrss
        << ",\"contexts\":" << contexts << ",\"long_wall_s\":" << long_wall << ",\"short_samples\":[";
    for(size_t i=0;i<count;++i) {
      if(i) std::cout << ',';
      std::cout << "{\"scheduled_us\":" << (100000+i*2000) << ",\"submitted_s\":" << samples[i].submitted
          << ",\"completed_s\":" << samples[i].completed << ",\"during_long\":" << samples[i].during;
      QUIXOTE_TRACE(std::cout << ",\"thread_id\":" << samples[i].thread_id;)
      std::cout << '}';
    }
    std::cout << "]}\n";
  } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
