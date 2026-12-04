// SPDX-License-Identifier: MIT
#include <arrow/api.h>
#include <arrow/acero/exec_plan.h>
#include <arrow/acero/options.h>
#include <arrow/compute/initialize.h>
#include <arrow/io/file.h>
#include <arrow/io/interfaces.h>
#include <arrow/util/thread_pool.h>
#include <parquet/arrow/reader.h>
#include <parquet/file_reader.h>
#include <quixote/arrow.h>
#include <quixote/parquet.h>
#include <quixote/tbb.h>
#include <oneapi/tbb/version.h>
#include <algorithm>
#include <charconv>
#include <chrono>
#include <dlfcn.h>
#include <functional>
#include <iomanip>
#include <iostream>
#include <limits>
#include <numeric>
#include <optional>
#include <sys/resource.h>
#include <variant>

namespace qe = quixote;
using Clock = std::chrono::steady_clock;
using Output = std::variant<qe::Table, std::shared_ptr<arrow::Table>>;
template<class T> T Take(arrow::Result<T> result) {
  if (!result.ok()) throw std::runtime_error(result.status().ToString());
  return std::move(result).ValueUnsafe();
}
void Check(arrow::Status status) { if (!status.ok()) throw std::runtime_error(status.ToString()); }
double Cpu() {
  rusage value{};
  if (getrusage(RUSAGE_SELF, &value)) throw std::runtime_error("getrusage failed");
  return value.ru_utime.tv_sec + value.ru_stime.tv_sec +
      (value.ru_utime.tv_usec + value.ru_stime.tv_usec) / 1e6;
}
int Number(std::string_view text) {
  int value = 0;
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
  if (error != std::errc{} || end != text.data() + text.size() || value <= 0)
    throw std::runtime_error("invalid Q6 numeric argument");
  return value;
}
qe::Query Q6(qe::Session& session, const std::string& path) {
  using namespace qe;
  using namespace std::chrono;
  return ScanParquet(session, path, std::vector<std::string>{
        "l_shipdate", "l_quantity", "l_extendedprice", "l_discount"})
      .Filter(Lit(sys_days{year{1994}/1/1}).LessEqual(Col("l_shipdate")))
      .Filter(Col("l_shipdate").Less(Lit(sys_days{year{1995}/1/1})))
      .Filter(LitDecimal("0.05").LessEqual(Col("l_discount")))
      .Filter(Col("l_discount").LessEqual(LitDecimal("0.07")))
      .Filter(Col("l_quantity").Less(LitDecimal("24")))
      .Select({Col("l_extendedprice").Multiply(Col("l_discount")).Sum().Alias("revenue")});
}
std::function<Output()> AceroQ6(const std::string& path,
    const std::shared_ptr<parquet::FileMetaData>& metadata,
    arrow::MemoryPool& pool, bool pre_buffer) {
  namespace cp = arrow::compute;
  namespace ac = arrow::acero;
  parquet::ArrowReaderProperties properties;
  properties.set_use_threads(true);
  properties.set_pre_buffer(pre_buffer);
  properties.set_batch_size(32768);
  properties.set_io_context(arrow::io::IOContext(&pool));
  parquet::arrow::FileReaderBuilder builder;
  Check(builder.Open(Take(arrow::io::ReadableFile::Open(path, &pool)),
                     parquet::ReaderProperties(&pool), metadata));
  builder.memory_pool(&pool)->properties(properties);
  std::shared_ptr<parquet::arrow::FileReader> reader = Take(builder.Build());
  std::shared_ptr<arrow::Schema> schema;
  Check(reader->GetSchema(&schema));
  if (schema->num_fields() != metadata->num_columns())
    throw std::runtime_error("Q6 benchmark requires a flat schema");
  std::vector<int> columns, groups(metadata->num_row_groups());
  std::iota(groups.begin(), groups.end(), 0);
  for (const char* name : {"l_shipdate", "l_quantity", "l_extendedprice", "l_discount"}) {
    const auto index = schema->GetFieldIndex(name);
    if (index < 0) throw std::runtime_error("Q6 field is absent or ambiguous");
    columns.push_back(index);
  }
  std::sort(columns.begin(), columns.end());
  arrow::FieldVector fields;
  for (auto index : columns) fields.push_back(schema->field(index));
  const auto source_schema = arrow::schema(std::move(fields));
  const auto decimal = arrow::decimal128(15, 2);
  auto compare = [](const char* function, const char* field,
                    std::shared_ptr<arrow::Scalar> value) {
    return cp::call(function, {cp::field_ref(field), cp::literal(std::move(value))});
  };
  std::vector<cp::Expression> predicates{
      compare("greater_equal", "l_shipdate", std::make_shared<arrow::Date32Scalar>(8766)),
      compare("less", "l_shipdate", std::make_shared<arrow::Date32Scalar>(9131)),
      compare("greater_equal", "l_discount", std::make_shared<arrow::Decimal128Scalar>(arrow::Decimal128(5), decimal)),
      compare("less_equal", "l_discount", std::make_shared<arrow::Decimal128Scalar>(arrow::Decimal128(7), decimal)),
      compare("less", "l_quantity", std::make_shared<arrow::Decimal128Scalar>(arrow::Decimal128(2400), decimal))};
  auto predicate = predicates[0];
  for (std::size_t i = 1; i != predicates.size(); ++i)
    predicate = cp::call("and_kleene", {std::move(predicate), predicates[i]});
  return [reader, groups, columns, source_schema, predicate, &pool]() -> Output {
    auto batches = Take(reader->GetRecordBatchGenerator(reader, groups, columns,
        arrow::internal::GetCpuThreadPool(), 1048576));
    auto source = ac::Declaration{"source", ac::SourceNodeOptions(source_schema,
        [batches = std::move(batches)]() mutable {
          return batches().Then([](const std::shared_ptr<arrow::RecordBatch>& batch)
              -> std::optional<cp::ExecBatch> {
            if (!batch) return std::nullopt;
            return cp::ExecBatch(*batch);
          });
        })};
    auto declaration = ac::Declaration::Sequence({std::move(source),
        {"filter", ac::FilterNodeOptions(predicate)},
        {"project", ac::ProjectNodeOptions({cp::call("multiply", {
            cp::field_ref("l_extendedprice"), cp::field_ref("l_discount")})}, {"value"})},
        {"aggregate", ac::AggregateNodeOptions({{"sum", nullptr, "value", "revenue"}})}});
    return Take(ac::DeclarationToTable(std::move(declaration), true, &pool));
  };
}
void Validate(const Output& output, const std::string& expected) {
  std::shared_ptr<arrow::Scalar> scalar;
  if (const auto* table = std::get_if<qe::Table>(&output)) {
    if (table->num_rows() != 1 || table->batches().size() != 1)
      throw std::runtime_error("Q6 result is not one batch/row");
    scalar = Take(qe::ToArrow(table->batches()[0])->column(0)->GetScalar(0));
  } else {
    const auto& arrow_table = std::get<std::shared_ptr<arrow::Table>>(output);
    if (arrow_table->num_rows() != 1 || arrow_table->num_columns() != 1)
      throw std::runtime_error("Q6 result is not one row/column");
    scalar = Take(arrow_table->column(0)->GetScalar(0));
  }
  if (!scalar->is_valid || !scalar->type->Equals(*arrow::decimal128(38, 4)) ||
      scalar->ToString() != expected)
    throw std::runtime_error("Q6 revenue differs: expected " + expected + ", got " + scalar->ToString());
}
std::string Library(const void* symbol) {
  Dl_info info{};
  if (!dladdr(symbol, &info) || !info.dli_fname) throw std::runtime_error("library observation failed");
  return info.dli_fname;
}
int main(int argc, char** argv) try {
  if (argc != 8) throw std::runtime_error("invalid Q6 arguments: ENGINE FILE ITERATIONS CPU IO CONTEXTS EXPECTED");
  const std::string engine(argv[1]), path(argv[2]), expected(argv[7]);
  const int iterations = Number(argv[3]), cpu = Number(argv[4]), io = Number(argv[5]), contexts = Number(argv[6]);
  if (engine != "plain" && engine != "tbb" && engine != "acero" && engine != "acero-buffered")
    throw std::runtime_error("invalid Q6 engine");
  Check(arrow::compute::Initialize());
  Check(arrow::SetCpuThreadPoolCapacity(cpu));
  Check(arrow::io::SetIOThreadPoolCapacity(io));
  const auto metadata = parquet::ParquetFileReader::OpenFile(path)->metadata();
  arrow::ProxyMemoryPool pool(arrow::system_memory_pool());
  std::shared_ptr<qe::Runtime> runtime;
  std::unique_ptr<qe::Session> session;
  std::optional<qe::Query> query;
  std::function<Output()> run;
  if (engine == "plain" || engine == "tbb") {
    const qe::RuntimeOptions options{static_cast<std::size_t>(cpu), static_cast<std::size_t>(io), 32 << 20};
    runtime = engine == "tbb" ? qe::MakeTbbRuntime(options) : qe::Runtime::Make(options);
    session = std::make_unique<qe::Session>(runtime, 8 << 20);
    query = Q6(*session, path);
    run = [&] { return query->Collect({.max_contexts = static_cast<std::size_t>(contexts)}); };
  } else {
    run = AceroQ6(path, metadata, pool, engine == "acero-buffered");
  }
  for (int i = 0; i != 2; ++i) Validate(run(), expected);
  std::vector<Output> results;
  results.reserve(iterations);
  const auto start = Clock::now(); const auto cpu_start = Cpu();
  for (int i = 0; i != iterations; ++i) results.push_back(run());
  const auto cpu_s = Cpu() - cpu_start;
  const auto elapsed = std::chrono::duration<double>(Clock::now() - start).count();
  for (const auto& output : results) Validate(output, expected);
  results.clear();
  uint64_t working = 0, held = 0;
  if (runtime) {
    working = runtime->stats().working_live_bytes; held = runtime->stats().held_bytes;
    if (working || held || runtime->stats().active_reserved_bytes)
      throw std::runtime_error("Q6 execution did not release its accounting");
    runtime->Close();
  }
  std::cout << std::setprecision(17)
      << "{\"engine\":" << std::quoted(engine) << ",\"rows\":" << metadata->num_rows()
      << ",\"iterations\":" << iterations << ",\"cpu_threads\":" << cpu << ",\"io_threads\":" << io
      << ",\"contexts\":" << (runtime ? contexts : 0) << ",\"warmups\":2,\"validated_results\":" << iterations + 2
      << ",\"result_rows\":1,\"result_nulls\":0,\"result_revenue\":" << std::quoted(expected)
      << ",\"result_type\":\"decimal128(38, 4)\",\"long_elapsed_s\":" << elapsed << ",\"cpu_s\":" << cpu_s
      << ",\"working_bytes\":" << working << ",\"held_bytes\":" << held
      << ",\"prepared_query\":true,\"query_construction_timed\":false,\"scalar_validation_timed\":false"
      << ",\"runtime_mib\":" << (runtime ? 32 : 0) << ",\"query_mib\":" << (runtime ? 8 : 0)
      << ",\"arrow_pool_peak\":" << pool.max_memory()
      << ",\"pre_buffer\":" << (engine == "acero-buffered" ? "true" : "false")
      << ",\"rows_to_readahead\":" << (runtime ? 0 : 1048576)
      << ",\"arrow_library\":" << std::quoted(Library(reinterpret_cast<const void*>(&arrow::GetCpuThreadPoolCapacity)))
      << ",\"tbb_library\":" << std::quoted(Library(reinterpret_cast<const void*>(&TBB_runtime_interface_version)))
      << "}\n";
  return 0;
} catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
