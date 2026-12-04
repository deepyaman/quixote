// SPDX-License-Identifier: MIT
#include "array_fixture.h"
#include "parquet/file.h"
#include "pipeline.h"
#include "query.h"
#include "quixote/error.h"
#include "runtime_factory.h"
#include <chrono>
#include <future>
#include <iostream>
#include <latch>

using namespace quixote;
using namespace quixote::detail;
using namespace std::chrono_literals;

struct Gate {
  std::atomic<bool> reading{false}, payload{false}, cancelled{false}, released{false};
  std::atomic<unsigned> reads_after_cancel{0};
  std::promise<void> header_read, body_read;
  std::latch resume_cpu{1}, resume_io{1};
  std::string mode;
  void Release() noexcept {
    if (!released.exchange(true)) { resume_io.count_down(); resume_cpu.count_down(); }
  }
};
Gate gate;

class ParkedCpu final : public Executor {
 public:
  explicit ParkedCpu(std::size_t workers) : inner_(MakeTestExecutor(workers)) {}
  bool Submit(std::function<void()> body) override {
    return inner_->Submit([body = std::move(body)] {
      if (gate.reading) gate.resume_cpu.wait();
      body();
    });
  }
  std::size_t capacity() const noexcept override { return inner_->capacity(); }
  std::size_t metadata_bytes() const noexcept override { return sizeof(*this) + inner_->metadata_bytes(); }
  bool IsWorker() const noexcept override { return inner_->IsWorker(); }
  void Drain() override { inner_->Drain(); }
  void Close() override { inner_->Close(); }
 private:
  std::unique_ptr<Executor> inner_;
};
std::unique_ptr<Executor> MakeParkedCpu(std::size_t workers) {
  return std::make_unique<ParkedCpu>(workers);
}

class ObservedFile final : public parquet_scan::File {
 public:
  explicit ObservedFile(const std::string& path) : inner_(parquet_scan::OpenFile(path)) {}
  int64_t size() const override { return inner_->size(); }
  bool CanReadAvailable() const noexcept override { return false; }
  std::size_t ReadAvailable(int64_t, std::span<std::byte>) const override { return 0; }
  void Read(int64_t offset, std::span<std::byte> out) const override {
    if (!armed) { inner_->Read(offset, out); return; }
    if (gate.cancelled) ++gate.reads_after_cancel;
    const bool first = !gate.reading.exchange(true);
    if (out.size() > (16 << 10) && !gate.payload.exchange(true)) {
      gate.body_read.set_value();
      if (gate.mode == "cancel") gate.resume_io.wait();
      if (gate.mode == "error") throw EngineError(ErrorCode::IO, "page body read failed");
    }
    inner_->Read(offset, out);
    if (first) gate.header_read.set_value();
  }
  bool armed = false;
 private:
  std::shared_ptr<parquet_scan::File> inner_;
};

int main(int argc, char** argv) try {
  CHECK(argc == 3);
  gate.mode = argv[2];
  CHECK(gate.mode == "complete" || gate.mode == "cancel" || gate.mode == "error");
  auto runtime = RuntimeAccess::Make({1, 1, 128ULL << 20}, MakeParkedCpu);
  Session session(runtime, 128ULL << 20);
  auto file = std::make_shared<ObservedFile>(argv[1]);
  auto scan = QueryAccess::Make(session, std::make_shared<Input>(parquet_scan::MakeScan(
      file, RuntimeAccess::Ledger(RuntimeAccess::Bind(session)))));
  auto query = scan.Filter(Col("x").Less(Lit(int64_t{512})))
      .Select({Col("x").Add(Col("y")).Sum()});
  auto header = gate.header_read.get_future(), payload = gate.body_read.get_future();
  file->armed = true;
  auto pending = QueryAccess::StartCollect(query, {{}, 1});
  const bool header_seen = header.wait_for(5s) == std::future_status::ready;
  const bool body_without_cpu = payload.wait_for(500ms) == std::future_status::ready;
  bool premature = false;
  if (gate.mode == "cancel") {
    session.Cancel();
    gate.cancelled = true;
    premature = pending.WaitFor(10ms);
  }
  // Drain the original reader too, before reporting its intended progress failure.
  gate.Release();
  std::optional<Table> output;
  bool expected_error = false;
  try { output = pending.Finish(); }
  catch (const EngineError& error) {
    expected_error = gate.mode == "cancel" ? error.code() == ErrorCode::Cancelled :
        gate.mode == "error" && error.code() == ErrorCode::IO &&
        std::string(error.what()) == "page body read failed";
  }
  runtime->Close();
  CHECK(runtime->stats().working_live_bytes == 0 && runtime->stats().active_reserved_bytes == 0);
  if (gate.mode == "complete") CHECK(output && Values(*output) == (std::vector<Cell>{1609564160}));
  else CHECK(expected_error);
  if (gate.mode == "cancel") CHECK(!premature && gate.reads_after_cancel == 0);
  std::cout << "header_seen=" << header_seen << " body_without_cpu=" << body_without_cpu << '\n';
  CHECK(header_seen && body_without_cpu);
} catch (const std::exception& error) {
  gate.Release();
  std::cerr << error.what() << '\n';
  return 1;
}
