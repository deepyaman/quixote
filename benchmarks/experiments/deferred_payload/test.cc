// SPDX-License-Identifier: MIT
#include <arrow/io/memory.h>
#include <parquet/column_writer.h>
#include <parquet/file_reader.h>
#include <parquet/file_writer.h>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <future>
#include <iostream>
#include <latch>
#include <thread>
#include <unistd.h>
#include "array_fixture.h"
#include "check.h"
#include "parquet/file.h"
#include "pipeline.h"
#include "query.h"
#include "quixote/error.h"
#include "quixote/parquet.h"
#include "runtime_factory.h"
#include "vendor/parquet/parquet_types.h"
#include "vendor/thrift/protocol/TCompactProtocol.h"
#include "vendor/thrift/transport/TBufferTransports.h"

using namespace quixote;
using namespace quixote::detail;
using namespace std::chrono_literals;

Executor* worker = nullptr;
std::unique_ptr<Executor> MakeWorker(ExecutorOptions options) {
  auto result = MakeTestExecutor(options);
  worker = result.get();
  return result;
}

struct ObservedFile final : parquet_scan::File {
  std::vector<std::byte> bytes;
  int64_t payload_begin = 0, payload_end = 0;
  bool planned = false, blocked = false, fail = false, block_size = false;
  mutable std::atomic<bool> size_waited{false};
  mutable std::atomic<uint64_t> payload_bytes{0};
  mutable std::latch entered{1}, release{1};
  int64_t size() const override {
    if (planned && block_size && !size_waited.exchange(true)) {
      entered.count_down(); release.wait();
    }
    return bytes.size();
  }
  bool CanReadAvailable() const noexcept override { return false; }
  std::size_t ReadAvailable(int64_t, std::span<std::byte>) const override { return 0; }
  void Read(int64_t offset, std::span<std::byte> out) const override {
    if (offset < 0 || offset > bytes.size() || out.size() > bytes.size() - offset)
      throw EngineError(ErrorCode::IO, "Parquet file truncated during read");
    if (planned) {
      CHECK(worker->IsWorker());
      const auto end = offset + static_cast<int64_t>(out.size());
      if (end > payload_begin && offset < payload_end) {
        payload_bytes += std::min(end, payload_end) - std::max(offset, payload_begin);
        if (out.size() > 16384) {
          if (fail) throw EngineError(ErrorCode::IO, "payload read failed");
          if (blocked) { entered.count_down(); release.wait(); }
        }
      }
    }
    std::memcpy(out.data(), bytes.data() + offset, out.size());
  }
};

std::shared_ptr<ObservedFile> Fixture(bool partial, bool v2) {
  auto out = arrow::io::BufferOutputStream::Create().ValueOrDie();
  auto schema = std::static_pointer_cast<parquet::schema::GroupNode>(
      parquet::schema::GroupNode::Make("schema", parquet::Repetition::REQUIRED, {
        parquet::schema::PrimitiveNode::Make("x", parquet::Repetition::REQUIRED, parquet::Type::INT64),
        parquet::schema::PrimitiveNode::Make("y", parquet::Repetition::REQUIRED, parquet::Type::INT64)}));
  parquet::WriterProperties::Builder properties;
  properties.disable_dictionary()->data_pagesize(128 << 10)->max_rows_per_page(20000);
  properties.data_page_version(v2 ? parquet::ParquetDataPageVersion::V2 : parquet::ParquetDataPageVersion::V1);
  if (partial) properties.enable_dictionary("x");
  auto writer = parquet::ParquetFileWriter::Open(out, schema, properties.build());
  std::vector<int64_t> x(131072), y(131072);
  for (int64_t i = 0; i < x.size(); ++i) {
    x[i] = partial && (i < 24576 || (i >= 114688 && i < 122880)) ? 1024 : i % 1024;
    y[i] = 2 * i;
  }
  auto* group = writer->AppendRowGroup();
  static_cast<parquet::Int64Writer*>(group->NextColumn())->WriteBatch(x.size(), nullptr, nullptr, x.data());
  static_cast<parquet::Int64Writer*>(group->NextColumn())->WriteBatch(y.size(), nullptr, nullptr, y.data());
  group->Close(); writer->Close();
  auto bytes = out->Finish().ValueOrDie();
  auto reader = parquet::ParquetFileReader::Open(std::make_shared<arrow::io::BufferReader>(bytes));
  const auto column = reader->metadata()->RowGroup(0)->ColumnChunk(1);
  if (partial) {
    auto page_rows = [&](int c) {
      using Transport = quixote_thrift::thrift::transport::TMemoryBuffer;
      using Protocol = quixote_thrift::thrift::protocol::TCompactProtocolT<Transport>;
      const auto offset = reader->metadata()->RowGroup(0)->ColumnChunk(c)->data_page_offset();
      auto input = std::make_shared<Transport>(const_cast<uint8_t*>(bytes->data()) + offset, 16384, Transport::OBSERVE);
      Protocol protocol(input); parquet_format::PageHeader header; header.read(&protocol);
      return header.data_page_header.num_values;
    };
    CHECK(page_rows(0) == 20000 && page_rows(1) == 16384);
  }
  auto file = std::make_shared<ObservedFile>();
  file->payload_begin = column->data_page_offset();
  file->payload_end = file->payload_begin + column->total_compressed_size();
  file->bytes.resize(bytes->size());
  std::memcpy(file->bytes.data(), bytes->data(), bytes->size());
  return file;
}

Query Scan(const Session& session, const std::shared_ptr<ObservedFile>& file) {
  auto query = QueryAccess::Make(session, std::make_shared<Input>(parquet_scan::MakeScan(
      file, RuntimeAccess::Ledger(RuntimeAccess::Bind(session)))));
  file->planned = true;
  return query;
}

int main(int argc, char** argv) {
  CHECK(argc == 2);
  const std::string mode = argv[1];
  auto file = Fixture(mode == "partial", mode == "rejected_v2");
  auto runtime = RuntimeAccess::Make({1, 1, 512U << 20}, MakeWorker);
  Session session(runtime, mode == "lean" ? (320U << 10) : (8U << 20));
  if (mode == "truncated_local") {
    std::string path = std::string(argv[0]) + ".truncated-XXXXXX";
    const int fd = ::mkstemp(path.data()); CHECK(fd >= 0);
    std::size_t position = 0;
    while (position < file->bytes.size()) {
      const auto n = ::write(fd, file->bytes.data() + position, file->bytes.size() - position);
      if (n < 0 && errno == EINTR) continue;
      CHECK(n > 0); position += n;
    }
    auto local = ScanParquet(session, path).Filter(Col("x").Less(Lit(int64_t{0})))
        .Select({Col("x").Add(Col("y")).Sum()});
    CHECK(::unlink(path.c_str()) == 0);
    CHECK(::ftruncate(fd, file->payload_end - 4096) == 0);
    CHECK(::close(fd) == 0);
    bool truncated = false;
    try { local.Collect({{}, 1}); }
    catch (const EngineError& error) { truncated = error.code() == ErrorCode::IO; }
    CHECK(truncated);
    CHECK(runtime->stats().working_live_bytes == 0 && runtime->stats().active_reserved_bytes == 0);
    return 0;
  }
  if (mode == "malformed") {
    using Transport = quixote_thrift::thrift::transport::TMemoryBuffer;
    using Protocol = quixote_thrift::thrift::protocol::TCompactProtocolT<Transport>;
    auto* first = reinterpret_cast<uint8_t*>(file->bytes.data()) + file->payload_begin;
    auto input = std::make_shared<Transport>(first, 16384, Transport::OBSERVE);
    Protocol protocol(input);
    parquet_format::PageHeader header;
    header.read(&protocol);
    const auto length = 16384 - input->available_read();
    header.uncompressed_page_size /= 2;
    auto output = std::make_shared<Transport>();
    Protocol changed(output); header.write(&changed);
    uint8_t* data; uint32_t size;
    output->getBuffer(&data, &size);
    CHECK(size == length);
    std::memcpy(first, data, size);
  }
  auto scan = Scan(session, file);
  if (mode == "truncated") file->bytes.resize(file->payload_begin + 32768);
  const bool empty = mode == "rejected" || mode == "rejected_v2" || mode == "malformed" ||
                     mode == "truncated" || mode == "size_wait" || mode == "size_cancel";
  auto filtered = scan.Filter(Col("x").Less(Lit(int64_t{empty ? 0 : 512})));
  auto query = filtered.Select({Col("x").Add(Col("y")).Sum()});
  if (mode == "lean") {
    bool completed = false;
    try {
      const auto result = query.Collect({{}, 1});
      CHECK(Values(result) == (std::vector<Cell>{8573059072LL}));
      completed = true;
    } catch (const EngineError& error) { CHECK(error.code() == ErrorCode::ResourceLimit); }
    CHECK(completed);
  } else if (mode == "project") {
    const auto result = filtered.Select({Col("x").Add(Col("y"))}).Collect({{}, 1});
    const auto values = Values(result);
    CHECK(values.size() == 65536);
    for (int64_t i = 0; i < values.size(); ++i) {
      const int64_t row = (i / 512) * 1024 + i % 512;
      CHECK(values[i] == Cell{2 * row + i % 512});
    }
  } else if (mode == "size_wait") {
    file->block_size = true;
    const Schema schema{{{"a", Type::Int64, false}}};
    auto short_query = session.FromTable(Table::FromBatches(schema, {FixtureBatch(schema, {{7}})}))
        .Select({Col("a").Sum()});
    auto long_result = std::async(std::launch::async, [&] { return query.Collect({{}, 1}); });
    file->entered.wait();
    auto short_result = std::async(std::launch::async, [&] { return short_query.Collect({{}, 1}); });
    const bool progressed = short_result.wait_for(1s) == std::future_status::ready;
    file->release.count_down();
    CHECK(Values(long_result.get()) == (std::vector<Cell>{std::nullopt}));
    CHECK(Values(short_result.get()) == (std::vector<Cell>{7}));
    CHECK(progressed);
  } else if (mode == "cancel" || mode == "size_cancel") {
    file->blocked = mode == "cancel";
    file->block_size = mode == "size_cancel";
    auto result = std::async(std::launch::async, [&] {
      try { query.Collect({{}, 1}); }
      catch (const EngineError& error) { return error.code() == ErrorCode::Cancelled; }
      return false;
    });
    file->entered.wait();
    session.Cancel();
    CHECK(result.wait_for(10ms) == std::future_status::timeout);
    file->release.count_down();
    CHECK(result.wait_for(5s) == std::future_status::ready && result.get());
  } else if (mode == "fail" || mode == "malformed" || mode == "truncated") {
    file->fail = mode == "fail";
    bool rejected = false;
    try { query.Collect({{}, 1}); }
    catch (const EngineError& error) {
      rejected = error.code() == (mode == "malformed" ? ErrorCode::Invalid : ErrorCode::IO);
    }
    CHECK(rejected);
  } else {
    CHECK(mode == "rejected" || mode == "rejected_v2" || mode == "selected" || mode == "partial");
    const auto result = query.Collect({{}, 1});
    if (mode == "rejected" || mode == "rejected_v2") {
      CHECK(Values(result) == (std::vector<Cell>{std::nullopt}));
      CHECK(file->payload_bytes * 2 < file->payload_end - file->payload_begin);
    } else {
      CHECK(Values(result) == (std::vector<Cell>{mode == "partial" ? 7302209536LL : 8573059072LL}));
      if (mode == "selected") CHECK(file->payload_bytes == file->payload_end - file->payload_begin);
    }
  }
  CHECK(runtime->stats().working_live_bytes == 0 && runtime->stats().active_reserved_bytes == 0);
  std::cout << mode << " payload_bytes=" << file->payload_bytes.load()
            << " column_bytes=" << file->payload_end - file->payload_begin << '\n';
}
