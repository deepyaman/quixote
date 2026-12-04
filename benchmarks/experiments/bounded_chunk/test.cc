// SPDX-License-Identifier: MIT
#include <arrow/io/memory.h>
#include <parquet/column_writer.h>
#include <parquet/file_writer.h>
#include <atomic>
#include <cstring>
#include <iostream>
#include <thread>
#include <vector>
#include "array_fixture.h"
#include "check.h"
#include "parquet/file.h"
#include "pipeline.h"
#include "query.h"
#include "runtime_factory.h"

using namespace quixote;
using namespace quixote::detail;

Executor* worker = nullptr;
std::unique_ptr<Executor> MakeWorker(ExecutorOptions options) {
  auto result = MakeTestExecutor(options);
  worker = result.get();
  return result;
}

struct ObservedFile final : parquet_scan::File {
  std::shared_ptr<arrow::Buffer> bytes;
  std::thread::id caller = std::this_thread::get_id();
  bool planned = false;
  mutable std::atomic<unsigned> reads{0}, available_attempts{0};
  mutable std::atomic<uint64_t> requested{0}, largest{0};
  int64_t size() const override { return bytes->size(); }
  bool CanReadAvailable() const noexcept override { return true; }
  std::size_t ReadAvailable(int64_t, std::span<std::byte>) const override {
    if (planned) ++available_attempts;
    return 0;
  }
  void Read(int64_t offset, std::span<std::byte> out) const override {
    CHECK(offset >= 0 && offset <= bytes->size() && out.size() <= bytes->size() - offset);
    if (planned) {
      CHECK(worker->IsWorker() && caller != std::this_thread::get_id());
      ++reads;
      requested += out.size();
      auto n = largest.load();
      while (n < out.size() && !largest.compare_exchange_weak(n, out.size())) {}
    }
    std::memcpy(out.data(), bytes->data() + offset, out.size());
  }
};

void Run(bool tight, int groups, int64_t rows) {
  auto file = std::make_shared<ObservedFile>();
  {
    auto out = arrow::io::BufferOutputStream::Create().ValueOrDie();
    auto schema = std::static_pointer_cast<parquet::schema::GroupNode>(
        parquet::schema::GroupNode::Make("schema", parquet::Repetition::REQUIRED, {
          parquet::schema::PrimitiveNode::Make("x", parquet::Repetition::REQUIRED, parquet::Type::INT64),
          parquet::schema::PrimitiveNode::Make("y", parquet::Repetition::REQUIRED, parquet::Type::INT64)}));
    parquet::WriterProperties::Builder properties;
    properties.disable_dictionary()->data_pagesize(128 << 10)->max_rows_per_page(20000);
    auto writer = parquet::ParquetFileWriter::Open(out, schema, properties.build());
    std::vector<int64_t> x(rows), y(rows);
    for (int64_t i = 0; i < rows; ++i) { x[i] = i % 1024; y[i] = 2 * i; }
    for (int g = 0; g < groups; ++g) {
      auto* group = writer->AppendRowGroup();
      static_cast<parquet::Int64Writer*>(group->NextColumn())->WriteBatch(x.size(), nullptr, nullptr, x.data());
      static_cast<parquet::Int64Writer*>(group->NextColumn())->WriteBatch(y.size(), nullptr, nullptr, y.data());
      group->Close();
    }
    writer->Close();
    file->bytes = out->Finish().ValueOrDie();
  }
  auto runtime = RuntimeAccess::Make({1, 1, 512U << 20}, MakeWorker);
  Session session(runtime, tight ? 640U << 10 : 128U << 20);
  auto query = QueryAccess::Make(session, std::make_shared<Input>(parquet_scan::MakeScan(
      file, RuntimeAccess::Ledger(RuntimeAccess::Bind(session)))));
  file->planned = true;
  auto result = query.Filter(Col("x").Less(Lit(int64_t{512})))
      .Select({Col("x").Add(Col("y")).Sum()}).Collect({{}, tight ? 1U : 8U});
  const int64_t expected = rows == 262144 ? 34325987328LL :
      groups == 8 ? 68584472576LL : 8573059072LL;
  CHECK(Values(result) == (std::vector<Cell>{expected}));
  CHECK(runtime->stats().working_live_bytes == 0 && runtime->stats().active_reserved_bytes == 0);
  std::cout << "reads=" << file->reads << " requested=" << file->requested
            << " largest=" << file->largest << " available=" << file->available_attempts << '\n';
  if (tight || rows == 262144) CHECK(file->reads > 2 && file->largest < (2U << 20));
  else {
    if (groups == 1) CHECK(file->reads == 2);
    else CHECK(file->reads == 16);
    CHECK(file->available_attempts == 0);
  }
}

int main(int argc, char** argv) {
  CHECK(argc == 2);
  const bool tight = std::string(argv[1]) == "tight";
  CHECK(tight || std::string(argv[1]) == "chunk");
  if (tight) {
    Run(true, 1, 131072);
    Run(false, 1, 262144);
  } else {
    Run(false, 1, 131072);
    Run(false, 8, 131072);
  }
}
