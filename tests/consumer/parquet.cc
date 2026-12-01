// SPDX-License-Identifier: Apache-2.0
#include <quixote/parquet.h>
#include <quixote/interchange.h>
#include "check.h"
#include "runtime_factory.h"
#include <algorithm>
#include <cstring>
#include <chrono>
#include <filesystem>
#include <unistd.h>
#ifdef QUIXOTE_CONSUMER_HOST_PARQUET
#include <parquet/file_reader.h>
#include <parquet/metadata.h>
#endif

int main(int argc, char** argv) {
  CHECK(argc == 3);
#ifdef QUIXOTE_CONSUMER_HOST_PARQUET
  auto host_reader = parquet::ParquetFileReader::OpenFile(argv[1]);
  CHECK(host_reader->metadata()->num_rows() == 4);
#endif
  ArrowSchema schema{}, decimal_schema{}; ArrowArray array{}, decimal_array{};
  {
    auto runtime = MakeConsumerRuntime({2, 1, 4 << 20});
    quixote::Session session(runtime, 2 << 20);
    auto query = quixote::ScanParquet(session, argv[1], std::vector<std::string>{"y", "x"})
      .Filter(quixote::Col("x").Less(quixote::Lit(int64_t{512})))
      .Select({quixote::Col("x").Add(quixote::Col("y")).Alias("z")});
    char pattern[] = "quixote-consumer-write-XXXXXX"; CHECK(mkdtemp(pattern));
    const auto directory = std::filesystem::path(pattern);
    struct Cleanup { std::filesystem::path path; ~Cleanup() { std::filesystem::remove_all(path); } } cleanup{directory};
    const auto written = (directory / "output.parquet").string();
    quixote::WriteParquet(query, written);
    auto profile = quixote::WriteParquetWithProfile(query, written, {.overwrite=true});
    auto writer = std::ranges::find(profile.operators, "ParquetWrite", &quixote::OperatorProfile::name);
    CHECK(writer != profile.operators.end() && !writer->parent_id);
    CHECK(writer->rows_in == 2 && writer->rows_out == 2);
    CHECK(writer->io_bytes == std::filesystem::file_size(written));
#ifdef QUIXOTE_CONSUMER_HOST_PARQUET
    CHECK(parquet::ParquetFileReader::OpenFile(written)->metadata()->num_rows() == 2);
#endif
    auto parts = quixote::ScanParquet(session, std::vector<std::string>{written, written});
    CHECK(parts.Collect().num_rows() == 4);
    query = quixote::ScanParquet(session, written);
    auto stream = query.Stream();
    auto batch = stream.Next(); CHECK(batch);
    quixote::ExportArray(*batch, &schema, &array);
    CHECK(!stream.Next());
    using namespace quixote;
    using namespace std::chrono;
    auto q6 = ScanParquet(session, argv[2], std::vector<std::string>{
        "l_shipdate", "l_quantity", "l_extendedprice", "l_discount"})
      .Filter(Lit(sys_days{year{1994}/1/1}).LessEqual(Col("l_shipdate")))
      .Filter(Col("l_shipdate").Less(Lit(sys_days{year{1995}/1/1})))
      .Filter(LitDecimal("0.05").LessEqual(Col("l_discount")))
      .Filter(Col("l_discount").LessEqual(LitDecimal("0.07")))
      .Filter(Col("l_quantity").Less(LitDecimal("24")))
      .Select({Col("l_extendedprice").Multiply(Col("l_discount")).Sum().Alias("revenue")});
    auto result = q6.Stream(); auto revenue = result.Next(); CHECK(revenue);
    ExportArray(*revenue, &decimal_schema, &decimal_array);
    CHECK(!result.Next());
  }
  CHECK(array.length == 2);
  int64_t values[2]; std::memcpy(values, array.children[0]->buffers[1], sizeof(values));
  CHECK(values[0] == 11 && values[1] == 43);
  array.release(&array); schema.release(&schema);
  CHECK(decimal_array.length == 1 && std::strcmp(decimal_schema.children[0]->format, "d:38,4") == 0);
  uint64_t revenue[2]; std::memcpy(revenue, decimal_array.children[0]->buffers[1], sizeof(revenue));
  CHECK(revenue[0] == 190000 && revenue[1] == 0);
  decimal_array.release(&decimal_array); decimal_schema.release(&decimal_schema);
}
