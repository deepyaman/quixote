// SPDX-License-Identifier: MIT
#include <arrow/api.h>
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
#include <atomic>
#include <bit>
#include <chrono>
#include <dlfcn.h>
#include <filesystem>
#include <functional>
#include <iomanip>
#include <iostream>
#include <sys/resource.h>
#include <thread>
#include <type_traits>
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
    if (argc < 8 || argc > 11)
      throw std::runtime_error("expected ENGINE ROWS WORKERS ITERATIONS NULLABLE CODEC DIRECTORY [ramp|noise|constant [DECIMAL_PRECISION [memory|parquet]]]");
    const std::string engine(argv[1]), codec(argv[6]);
    const std::string pattern = argc >= 9 ? argv[8] : "ramp";
    const int precision = argc >= 10 ? std::stoi(argv[9]) : 0;
    const std::string source_mode = argc == 11 ? argv[10] : "memory";
    const auto rows = std::stoull(argv[2]), workers = std::stoull(argv[3]), iterations = std::stoull(argv[4]);
    const bool nullable = std::stoi(argv[5]) != 0;
    const bool reference = engine == "arrow" || engine == "arrow-batch" || engine == "arrow-delta" || engine == "arrow-batch-delta";
    const bool delta = engine == "arrow-delta" || engine == "arrow-batch-delta";
    if ((engine != "plain" && engine != "tbb" && !reference) ||
        (pattern != "ramp" && pattern != "noise" && pattern != "constant") ||
        (codec != "zstd" && codec != "uncompressed") || !workers || !iterations || rows > INT32_MAX ||
        (source_mode != "memory" && source_mode != "parquet") || (reference && source_mode == "parquet") ||
        (argc >= 10 && (precision < (source_mode == "parquet" ? 0 : 1) || precision > 38 || (delta && precision > 18))))
      throw std::runtime_error("invalid writer probe arguments");
    std::string temporary = (std::filesystem::path(argv[7]) / "writer-XXXXXX").string();
    if (!mkdtemp(temporary.data())) throw std::runtime_error("cannot create probe directory");
    struct Cleanup { std::string path; ~Cleanup() { std::filesystem::remove_all(path); } } cleanup{temporary};
    const auto path = temporary + "/output.parquet";
    const auto type = precision ? arrow::decimal128(precision, std::min(precision, 2)) : arrow::int64();
    auto fill = [&]<class Builder>(Builder& x, Builder& y) {
      Check(x.Reserve(rows)); Check(y.Reserve(rows));
      int64_t limit = 1;
      if (precision && precision <= 18) {
        for (int i = 0; i < precision; ++i) limit *= 10;
        --limit;
      }
      auto append = [&](Builder& builder, int64_t value) {
        if constexpr (std::is_same_v<Builder, arrow::Decimal128Builder>) {
          if (precision <= 18) value %= limit;
          builder.UnsafeAppend(arrow::Decimal128(value));
        } else builder.UnsafeAppend(value);
      };
      uint64_t noise = 1;
      auto random = [&] { noise ^= noise << 13; noise ^= noise >> 7; noise ^= noise << 17; return std::bit_cast<int64_t>(noise); };
      for (uint64_t r = 0; r < rows; ++r) {
        append(x, pattern == "ramp" ? int64_t(r) : pattern == "constant" ? 42 : random());
        const auto value = pattern == "ramp" ? int64_t((r * 17) % 65536) - 30000 : pattern == "constant" ? -29 : random();
        if (nullable && r % 7 == 0) y.UnsafeAppendNull(); else append(y, value);
      }
      return std::vector<std::shared_ptr<arrow::ChunkedArray>>{
          std::make_shared<arrow::ChunkedArray>(Take(x.Finish())),
          std::make_shared<arrow::ChunkedArray>(Take(y.Finish()))};
    };
    auto arrays = [&] {
      if (precision) { arrow::Decimal128Builder x(type), y(type); return fill(x, y); }
      arrow::Int64Builder x, y; return fill(x, y);
    }();
    auto input = arrow::Table::Make(arrow::schema({arrow::field("x", type, false),
        arrow::field("y", type, nullable)}), arrays);
    const auto source_path = temporary + "/input.parquet";
    std::string source_physical_type;
    uint64_t source_bytes = 0;
    if (source_mode == "parquet") {
      auto source_file = Take(arrow::io::FileOutputStream::Open(source_path));
      auto properties = parquet::WriterProperties::Builder().disable_dictionary()->disable_statistics()
          ->enable_store_decimal_as_integer()->write_batch_size(8192)->max_rows_per_page(8192)
          ->data_pagesize(1 << 20)
          ->compression(codec == "zstd" ? parquet::Compression::ZSTD : parquet::Compression::UNCOMPRESSED)
          ->compression_level(1)->build();
      Check(parquet::arrow::WriteTable(*input, arrow::default_memory_pool(), source_file, 131072, properties));
      Check(source_file->Close());
      source_bytes = std::filesystem::file_size(source_path);
      source_physical_type = parquet::TypeToString(
          parquet::ParquetFileReader::OpenFile(source_path)->metadata()->schema()->Column(0)->physical_type());
    }
    arrow::TableBatchReader batches(*input); batches.set_chunksize(32768);
    std::vector<qe::Batch> native_batches;
    while (auto batch = Take(batches.Next())) native_batches.push_back(qe::FromArrow(batch));
    const auto native_type = precision ? qe::Type::Decimal128(precision, std::min(precision, 2)) : qe::Type::Int64;
    qe::Schema schema{{{"x", native_type, false, {}}, {"y", native_type, nullable, {}}}, {}};
    auto native = qe::Table::FromBatches(schema, std::move(native_batches));
    std::shared_ptr<qe::Runtime> runtime;
    std::unique_ptr<qe::Session> session;
    arrow::ProxyMemoryPool pool(arrow::system_memory_pool());
    std::function<void()> write;
    if (reference) {
      Check(arrow::SetCpuThreadPoolCapacity(workers));
      parquet::WriterProperties::Builder builder;
      builder.memory_pool(&pool)
          ->disable_dictionary()->disable_statistics()->data_page_version(parquet::ParquetDataPageVersion::V2)
          ->compression(codec == "zstd" ? parquet::Compression::ZSTD : parquet::Compression::UNCOMPRESSED)
          ->write_batch_size(8192)->max_rows_per_page(8192)->data_pagesize(1 << 20)->max_row_group_length(131072);
      if (codec == "zstd") builder.compression_level(1);
      if (precision) builder.enable_store_decimal_as_integer();
      if (delta) builder.encoding(parquet::Encoding::DELTA_BINARY_PACKED);
      auto properties = builder.build();
      auto arrow_properties = parquet::ArrowWriterProperties::Builder().set_use_threads(workers > 1)->build();
      write = [&, properties, arrow_properties] {
        auto output = Take(arrow::io::FileOutputStream::Open(path + ".tmp"));
        if (engine == "arrow-batch" || engine == "arrow-batch-delta") {
          auto writer = Take(parquet::arrow::FileWriter::Open(*input->schema(), &pool, output, properties, arrow_properties));
          arrow::TableBatchReader reader(*input); reader.set_chunksize(32768);
          while (auto batch = Take(reader.Next())) Check(writer->WriteRecordBatch(*batch));
          Check(writer->Close());
        } else Check(parquet::arrow::WriteTable(*input, &pool, output, 131072, properties, arrow_properties));
        Check(output->Close());
        std::filesystem::rename(path + ".tmp", path);
      };
    } else {
      runtime = engine == "tbb" ? qe::MakeTbbRuntime({workers, 1, 128 << 20}) : qe::Runtime::Make({workers, 1, 128 << 20});
      session = std::make_unique<qe::Session>(runtime, 64 << 20);
      auto query = source_mode == "parquet" ? qe::ScanParquet(*session, source_path) : session->FromTable(native);
      write = [&, query] {
        qe::WriteParquet(query, path, {.compression=codec == "zstd" ? qe::ParquetCompression::Zstd : qe::ParquetCompression::Uncompressed,
            .row_group_rows=131072, .page_rows=8192, .overwrite=true}, {.max_contexts=workers});
      };
    }
    uint64_t plain_pages = 0, delta_pages = 0;
    std::string physical_type;
    auto validate = [&] {
      auto reader = Take(parquet::arrow::OpenFile(Take(arrow::io::ReadableFile::Open(path)), arrow::default_memory_pool()));
      auto output = Take(reader->ReadTable());
      if (!output->Equals(*input)) throw std::runtime_error("written file differs from input schema/values/nulls");
      plain_pages = delta_pages = 0;
      auto file = parquet::ParquetFileReader::OpenFile(path);
      physical_type = parquet::TypeToString(file->metadata()->schema()->Column(0)->physical_type());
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
    void (*stop_profile)() = nullptr;
    if (const char* profile = std::getenv("QUIXOTE_WRITE_PROFILE")) {
      auto start = reinterpret_cast<int (*)(const char*)>(dlsym(RTLD_DEFAULT, "ProfilerStart"));
      stop_profile = reinterpret_cast<void (*)()>(dlsym(RTLD_DEFAULT, "ProfilerStop"));
      if (!start || !stop_profile || !std::filesystem::path(profile).is_absolute() ||
          std::filesystem::exists(profile) || !start(profile)) throw std::runtime_error("cannot start profile");
    }
    const double before_cpu = Cpu(); const auto before = Clock::now();
    for (uint64_t i = 0; i < iterations; ++i) write();
    const double wall = std::chrono::duration<double>(Clock::now() - before).count(), cpu = Cpu() - before_cpu;
    if (stop_profile) stop_profile();
    sampler.request_stop(); sampler.join();
    validate();
    rusage usage{}; getrusage(RUSAGE_SELF, &usage);
#ifdef __APPLE__
    usage.ru_maxrss /= 1024;  // macOS reports bytes; the JSON field uses KiB.
#endif
    if (runtime && (runtime->stats().working_live_bytes || runtime->stats().active_reserved_bytes || runtime->stats().held_bytes))
      throw std::runtime_error("writer retained query resources");
    std::cout << std::setprecision(12) << "{\"engine\":\"" << engine << "\",\"rows\":" << rows
        << ",\"workers\":" << workers << ",\"iterations\":" << iterations << ",\"nullable\":" << nullable
        << ",\"codec\":\"" << codec << "\",\"wall_s\":" << wall << ",\"cpu_s\":" << cpu
        << ",\"pattern\":\"" << pattern << "\",\"plain_pages\":" << plain_pages << ",\"delta_pages\":" << delta_pages
        << ",\"decimal_precision\":" << precision << ",\"physical_type\":\"" << physical_type << '"'
        << ",\"source\":\"" << source_mode << "\",\"source_physical_type\":\"" << source_physical_type << '"'
        << ",\"source_bytes\":" << source_bytes
        << ",\"file_bytes\":" << std::filesystem::file_size(path) << ",\"sampled_working_peak\":" << sampled_peak
        << ",\"arrow_pool_peak\":" << pool.max_memory() << ",\"process_peak_rss_kib\":" << usage.ru_maxrss << "}\n";
  } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
