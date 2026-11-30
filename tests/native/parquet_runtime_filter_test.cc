// SPDX-License-Identifier: Apache-2.0
#include <arrow/io/memory.h>
#include <arrow/result.h>
#include <parquet/column_writer.h>
#include <parquet/file_writer.h>
#include <parquet/file_reader.h>
#include <parquet/metadata.h>
#include <cstring>
#include <latch>
#include "array_fixture.h"
#include "check.h"
#include "pipeline.h"
#include "query.h"
#include "parquet/file.h"
#include "runtime_factory.h"
#include "quixote/error.h"

using namespace quixote;
using namespace quixote::detail;

struct ObservedFile : parquet_scan::File {
  std::shared_ptr<arrow::Buffer> bytes;
  bool planned = false, block = false;
  mutable std::latch started{1}, release{1};
  mutable std::atomic<bool> blocked{false};
  mutable std::atomic<int> data_reads{0};
  std::vector<std::pair<int64_t, int64_t>> forbidden;
  int64_t size() const override { return bytes->size(); }
  bool CanReadAvailable() const noexcept override { return false; }
  std::size_t ReadAvailable(int64_t, std::span<std::byte>) const override { return 0; }
  void Read(int64_t offset, std::span<std::byte> output) const override {
    if (planned) {
      ++data_reads;
      if (block && !blocked.exchange(true)) { started.count_down(); release.wait(); }
      for (auto [begin, end] : forbidden)
        CHECK(offset >= end || offset + output.size() <= begin);
    }
    CHECK(offset >= 0 && offset + output.size() <= bytes->size());
    std::memcpy(output.data(), bytes->data() + offset, output.size());
  }
};

int main() {
  auto bytes = arrow::io::BufferOutputStream::Create().ValueOrDie();
  auto schema = std::static_pointer_cast<parquet::schema::GroupNode>(
      parquet::schema::GroupNode::Make("schema", parquet::Repetition::REQUIRED, {
          parquet::schema::PrimitiveNode::Make("payload", parquet::Repetition::REQUIRED, parquet::Type::INT64),
          parquet::schema::PrimitiveNode::Make("key", parquet::Repetition::OPTIONAL, parquet::Type::INT64)}));
  parquet::WriterProperties::Builder properties;
  properties.disable_dictionary();
  auto writer = parquet::ParquetFileWriter::Open(bytes, schema, properties.build());
  const int64_t keys[][3] = {{100, 101, 102}, {2, 6, 9}, {4, 7, 0}};
  const int64_t payload[]{20, 30, 40};
  for (const auto& values : keys) {
    auto group = writer->AppendRowGroup();
    static_cast<parquet::Int64Writer*>(group->NextColumn())->WriteBatch(3, nullptr, nullptr, payload);
    const int16_t levels[]{1, int16_t(values[0] != 4), 1};
    static_cast<parquet::Int64Writer*>(group->NextColumn())->WriteBatch(3, levels, nullptr, values);
    group->Close();
  }
  writer->Close();
  auto file = std::make_shared<ObservedFile>();
  file->bytes = bytes->Finish().ValueOrDie();
  auto metadata = parquet::ParquetFileReader::Open(std::make_shared<arrow::io::BufferReader>(file->bytes))->metadata();
  const Schema rhs{{{"k", Type::Int64, true, {}}}, {}};
  for (size_t threads : {1, 8}) {
    auto runtime = RuntimeAccess::Make({threads, 2, 16 << 20}, MakeTestExecutor);
    Session session(runtime, 8 << 20);
    file->planned = false;
    auto scan = QueryAccess::Make(session, std::make_shared<Input>(
        parquet_scan::MakeScan(file, RuntimeAccess::Ledger(RuntimeAccess::Bind(session)))));
    auto build = session.FromTable(Table::FromBatches(rhs, {FixtureBatch(rhs, {{4, {}, 7}})}));
    file->forbidden.clear();
    for (auto [g, c] : {std::pair{0, 0}, {0, 1}, {1, 0}}) {
      const auto chunk = metadata->RowGroup(g)->ColumnChunk(c);
      const auto start = chunk->data_page_offset();
      file->forbidden.emplace_back(start, start + chunk->total_compressed_size());
    }
    file->planned = true;
    for (auto type : {JoinType::Inner, JoinType::LeftSemi}) {
      CHECK(Values(scan.Join(build, {"key"}, {"k"}, type).Collect({{}, threads})) ==
            (std::vector<Cell>{20, 40}));
    }
    // The outer join selects keys 4 and 7. The middle row group overlaps
    // those bounds but contains neither key, so its payload can stay unread.
    auto broad = session.FromTable(Table::FromBatches(rhs, {
        FixtureBatch(rhs, {{2, 4, 6, 7, 9, 100, 101, 102}})}));
    auto nested = scan.Join(broad, {"key"}, {"k"}, JoinType::LeftSemi);
    CHECK(Values(nested.Join(build, {"key"}, {"k"}).Collect({{}, threads})) ==
          (std::vector<Cell>{20, 40}));
    // Nearly every payload value occurs in the second build key. Only the
    // sparse first key needs to be read from groups with no matching rows.
    const Schema pairs{{{"k", Type::Int64, true, {}}, {"v", Type::Int64, false, {}}}, {}};
    std::vector<Cell> first, second;
    for (int64_t value = 20; value <= 40; ++value) {
      if (value == 30) continue;
      first.push_back(value == 21 ? -100 : value == 40 ? 7 : 4);
      second.push_back(value);
    }
    auto paired = session.FromTable(Table::FromBatches(pairs, {FixtureBatch(pairs, {first, second})}));
    CHECK(Values(scan.Join(paired, {"key", "payload"}, {"k", "v"}).Collect({{}, threads})) ==
          (std::vector<Cell>{20, 40}));
    auto empty = session.FromTable(Table::FromBatches(rhs, {}));
    auto reads = file->data_reads.load();
    CHECK(scan.Join(empty, {"key"}, {"k"}).Collect().num_rows() == 0);
    CHECK(file->data_reads == reads);
    file->forbidden.clear();
    auto overflow = LitDecimal("99999999999999999999999999999999999999").Add(LitDecimal("1")).Less(LitDecimal("0"));
    for (auto right : {build, empty}) {
      bool threw = false;
      try { scan.Filter(overflow).Join(right, {"key"}, {"k"}).Collect(); }
      catch (const EngineError& e) { threw = e.code() == ErrorCode::Invalid; }
      CHECK(threw);
    }
    const Schema composite{{{"k", Type::Int64, true, {}}, {"v", Type::Int64, false, {}},
                             {"w", Type::Int64, false, {}}}, {}};
    auto tuples = session.FromTable(Table::FromBatches(composite,
        {FixtureBatch(composite, {{4, 7, 7, {}}, {20, 20, 40, 40}, {4, 7, 7, 7}})}));
    CHECK(Values(scan.Join(tuples, {"key", "payload", "key"}, {"k", "v", "w"}, JoinType::LeftSemi,
                           Col("v").Less(Lit(int64_t{30}))).Collect({{}, threads})) ==
          (std::vector<Cell>{20}));
    auto blocked = std::make_shared<ObservedFile>();
    blocked->bytes = file->bytes;
    auto blocked_scan = QueryAccess::Make(session, std::make_shared<Input>(
        parquet_scan::MakeScan(blocked, RuntimeAccess::Ledger(RuntimeAccess::Bind(session)))));
    blocked->block = blocked->planned = true;
    auto collecting = QueryAccess::StartCollect(blocked_scan.Join(build, {"key"}, {"k"}), {{}, threads});
    blocked->started.wait();
    session.Cancel();
    blocked->release.count_down();
    bool cancelled = false;
    try { collecting.Finish(); }
    catch (const EngineError& error) { cancelled = error.code() == ErrorCode::Cancelled; }
    CHECK(cancelled);
    Session tight(runtime, 32 << 10);
    file->planned = false;
    auto tight_scan = QueryAccess::Make(tight, std::make_shared<Input>(
        parquet_scan::MakeScan(file, RuntimeAccess::Ledger(RuntimeAccess::Bind(tight)))));
    auto tight_build = tight.FromTable(Table::FromBatches(rhs, {FixtureBatch(rhs, {{4, {}, 7}})}));
    bool limited = false;
    try { tight_scan.Join(tight_build, {"key"}, {"k"}).Collect(); }
    catch (const EngineError& error) { limited = error.code() == ErrorCode::ResourceLimit; }
    CHECK(limited);
    CHECK(runtime->stats().working_live_bytes == 0 && runtime->stats().active_reserved_bytes == 0);
  }
}
