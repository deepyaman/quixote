// SPDX-License-Identifier: MIT
#include <arrow/io/memory.h>
#include <parquet/column_writer.h>
#include <parquet/file_writer.h>
#include <atomic>
#include <chrono>
#include <cstring>
#include <future>
#include <iostream>
#include <latch>
#include "array_fixture.h"
#include "check.h"
#include "parquet/file.h"
#include "pipeline.h"
#include "query.h"
#include "quixote/error.h"
#include "runtime_factory.h"

using namespace quixote;
using namespace quixote::detail;
using namespace std::chrono_literals;

struct GatedFile final : parquet_scan::File {
  std::vector<std::byte> bytes;
  bool armed = false, block = true;
  mutable std::atomic<bool> gated{false};
  mutable std::promise<void> entered;
  mutable std::latch release{1};
  int64_t size() const override { return bytes.size(); }
  bool CanReadAvailable() const noexcept override { return false; }
  std::size_t ReadAvailable(int64_t, std::span<std::byte>) const override { return 0; }
  void Read(int64_t offset, std::span<std::byte> out) const override {
    if (offset < 0 || offset > bytes.size() || out.size() > bytes.size() - offset)
      throw EngineError(ErrorCode::IO, "Parquet file truncated during read");
    if (armed && block && !gated.exchange(true)) {
      entered.set_value();
      release.wait();
    }
    std::memcpy(out.data(), bytes.data() + offset, out.size());
  }
};

std::shared_ptr<GatedFile> Fixture(const std::string& mode) {
  const bool nullable = mode == "nullable";
  auto out = arrow::io::BufferOutputStream::Create().ValueOrDie();
  auto schema = std::static_pointer_cast<parquet::schema::GroupNode>(
      parquet::schema::GroupNode::Make("schema", parquet::Repetition::REQUIRED, {
        parquet::schema::PrimitiveNode::Make("x", nullable ? parquet::Repetition::OPTIONAL :
            parquet::Repetition::REQUIRED, parquet::Type::INT64)}));
  parquet::WriterProperties::Builder properties;
  properties.disable_dictionary()->data_pagesize(mode == "ragged" ? 4096 : (1 << 20));
  properties.data_page_version(parquet::ParquetDataPageVersion::V2);
  if (mode == "dictionary") properties.enable_dictionary("x");
  if (mode == "compressed") properties.compression(parquet::Compression::ZSTD);
  auto writer = parquet::ParquetFileWriter::Open(out, schema, properties.build());
  const std::vector<int64_t> groups = mode == "ragged" ?
      std::vector<int64_t>{1, 32768, 16384, 16384} : std::vector<int64_t>{65537};
  int64_t row = 0;
  for (auto rows : groups) {
    std::vector<int64_t> values;
    std::vector<int16_t> levels;
    for (int64_t i = 0; i < rows; ++i, ++row) {
      const bool valid = !nullable || row != 123;
      levels.push_back(valid);
      if (valid) values.push_back(row == 32768 ? -3 : row == 65536 ? 5 : 2);
    }
    auto* group = writer->AppendRowGroup();
    static_cast<parquet::Int64Writer*>(group->NextColumn())->WriteBatch(
        rows, nullable ? levels.data() : nullptr, nullptr, values.data());
    group->Close();
  }
  writer->Close();
  auto data = out->Finish().ValueOrDie();
  auto file = std::make_shared<GatedFile>();
  file->bytes.resize(data->size());
  std::memcpy(file->bytes.data(), data->data(), data->size());
  return file;
}

int main(int argc, char** argv) try {
  CHECK(argc == 2);
  const std::string mode = argv[1];
  CHECK(mode == "plain" || mode == "nullable" || mode == "dictionary" ||
        mode == "ragged" || mode == "nested" || mode == "compressed" ||
        mode == "cancel" || mode == "held" || mode == "bound_enforced");
  auto runtime = MakeTestRuntime({1, 1, 64ULL << 20});
  Session long_session(runtime, 64ULL << 20), short_session(runtime, 48ULL << 20);
  auto file = Fixture(mode);
  auto input = std::make_shared<Input>(parquet_scan::MakeScan(
      file, RuntimeAccess::Ledger(RuntimeAccess::Bind(long_session))));
  auto scan = QueryAccess::Make(long_session, input);
  file->armed = true;
  auto query = mode == "nested" ?
      scan.Filter(Col("x").Less(Lit(int64_t{3})))
          .Select({Col("x").Add(Lit(int64_t{1})).Add(Lit(int64_t{2})).Sum()}) :
      scan.Select({Col("x").Sum()});
  if (mode == "bound_enforced") {
    file->block = false;
    bool rejected = false;
    try { query.Collect({{}, 1}); }
    catch (const EngineError& error) {
      rejected = error.code() == ErrorCode::Internal;
      std::cout << error.what() << '\n';
    }
    CHECK(runtime->stats().working_live_bytes == 0 && runtime->stats().active_reserved_bytes == 0);
    CHECK(rejected);
    return 0;
  }

  auto entered = file->entered.get_future();
  auto long_pending = QueryAccess::StartCollect(query, {{}, 1});
  const bool saw_io = entered.wait_for(5s) == std::future_status::ready;
  if (!saw_io) {
    file->release.count_down();
    (void)long_pending.Finish();
    CHECK(saw_io);
  }
  const Schema schema{{{"a", Type::Int64, false}}};
  auto short_query = short_session.FromTable(Table::FromBatches(schema,
      {FixtureBatch(schema, {{7}})})).Select({Col("a").Sum()});
  auto short_pending = QueryAccess::StartCollect(short_query, {{}, 1});
  const bool independent = short_pending.WaitFor(1s);
  const auto during = runtime->stats();
  bool premature_cancel = false;
  if (mode == "cancel") {
    long_session.Cancel();
    premature_cancel = long_pending.WaitFor(10ms);
  }
  // Release and drain accepted work before checking the intended baseline loss.
  file->release.count_down();
  std::optional<Table> result;
  bool cancelled = false;
  try { result = long_pending.Finish(); }
  catch (const EngineError& error) {
    if (mode != "cancel") throw;
    cancelled = error.code() == ErrorCode::Cancelled;
  }
  auto short_result = short_pending.Finish();
  CHECK(Values(short_result) == (std::vector<Cell>{7}));
  if (mode == "cancel") CHECK(cancelled && !premature_cancel);
  else {
    CHECK(result);
    CHECK(Values(*result) == (std::vector<Cell>{mode == "nested" ? 327675 :
        mode == "nullable" ? 131070 : 131072}));
  }
  if (mode == "held") {
    bool rejected = false;
    try { query.Collect({{}, 1}); }
    catch (const EngineError& error) {
      rejected = error.code() == ErrorCode::ResourceLimit &&
          std::string(error.what()).find("caller-held") != std::string::npos;
    }
    CHECK(rejected);
  }
  runtime->Close();
  CHECK(runtime->stats().working_live_bytes == 0 && runtime->stats().active_reserved_bytes == 0);
  std::cout << "mode=" << mode << " independent=" << independent
            << " reserved=" << during.active_reserved_bytes
            << " working=" << during.working_live_bytes << '\n';
  CHECK(independent == (mode != "compressed"));
} catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}
