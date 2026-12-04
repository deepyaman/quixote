// SPDX-License-Identifier: MIT
#pragma once
#include "executor.h"
#include "parquet/file.h"
#include "pipeline.h"
#include "query.h"
#include "tbb/executor.h"
#include <chrono>
#include <fstream>
#include <mutex>
#include <thread>

// Diagnostic-only wrappers: normal timing takes the unwrapped production path.
namespace probe {
using Clock = std::chrono::steady_clock;
struct Event {
  const char* name;
  Clock::time_point start, end;
  std::thread::id thread;
  uint64_t bytes;
};
class Trace {
 public:
  void Add(const char* name, Clock::time_point start, uint64_t bytes = 0) noexcept {
    Event event{name, start, Clock::now(), std::this_thread::get_id(), bytes};
    std::lock_guard lock(mutex_);
    try { events_.push_back(event); } catch (...) { failed_ = true; }
  }
  void Clear() { std::lock_guard lock(mutex_); events_.clear(); }
  void Save(const std::string& path) const {
    if (failed_) throw std::runtime_error("trace allocation failed");
    std::ofstream out(path);
    out.exceptions(std::ios::failbit | std::ios::badbit);
    out << "{\"traceEvents\":[";
    auto origin = Clock::now();
    for (const auto& event : events_) origin = std::min(origin, event.start);
    std::vector<std::thread::id> threads;
    bool first = true;
    for (const auto& event : events_) {
      if (!first) out << ',';
      first = false;
      const auto us = std::chrono::duration<double, std::micro>(event.start - origin).count();
      const auto duration = std::chrono::duration<double, std::micro>(event.end - event.start).count();
      auto thread = std::find(threads.begin(), threads.end(), event.thread);
      if (thread == threads.end()) { threads.push_back(event.thread); thread = threads.end() - 1; }
      out << "{\"name\":\"" << event.name << "\",\"ph\":\"X\",\"pid\":1,\"tid\":" << (thread - threads.begin())
          << ",\"ts\":" << us << ",\"dur\":" << duration << ",\"args\":{\"bytes\":" << event.bytes << "}}";
    }
    out << "]}\n";
  }
 private:
  std::mutex mutex_;
  std::vector<Event> events_;
  bool failed_ = false;
};
inline Trace* trace = nullptr;
inline bool tbb = false;
class Executor final : public quixote::detail::Executor {
 public:
  explicit Executor(std::size_t workers)
      : inner_(tbb ? quixote::detail::MakeTbbExecutor(workers) : quixote::detail::MakeThreadPool(workers)) {}
  bool Submit(std::function<void()> body) override {
    const auto submit = Clock::now();
    return inner_->Submit([body = std::move(body), submit] {
      trace->Add("cpu_queue", submit);
      const auto start = Clock::now();
      body();
      trace->Add("cpu", start);
    });
  }
  std::size_t capacity() const noexcept override { return inner_->capacity(); }
  std::size_t metadata_bytes() const noexcept override { return inner_->metadata_bytes(); }
  bool IsWorker() const noexcept override { return inner_->IsWorker(); }
  void Drain() override { inner_->Drain(); }
  void Close() override { inner_->Close(); }
 private:
  std::unique_ptr<quixote::detail::Executor> inner_;
};
inline Executor* executor = nullptr;
inline std::unique_ptr<quixote::detail::Executor> MakeExecutor(std::size_t workers) {
  auto value = std::make_unique<Executor>(workers);
  executor = value.get();
  return value;
}
class File final : public quixote::detail::parquet_scan::File {
 public:
  explicit File(const std::string& path) : inner_(quixote::detail::parquet_scan::OpenFile(path)) {}
  int64_t size() const override { return inner_->size(); }
  bool CanReadAvailable() const noexcept override { return inner_->CanReadAvailable(); }
  bool planned = false;
  std::size_t ReadAvailable(int64_t offset, std::span<std::byte> bytes) const override {
    const auto start = Clock::now();
    const auto got = inner_->ReadAvailable(offset, bytes);
    trace->Add(got ? (planned ? "read_ready" : "metadata") : "read_try", start, got);
    return got;
  }
  void Read(int64_t offset, std::span<std::byte> bytes) const override {
    const auto start = Clock::now();
    inner_->Read(offset, bytes);
    trace->Add(planned ? "read" : "metadata", start, bytes.size());
  }
 private:
  std::shared_ptr<quixote::detail::parquet_scan::File> inner_;
};
inline quixote::Query Scan(const quixote::Session& session, const std::string& path) {
  using namespace quixote::detail;
  auto file = std::make_shared<File>(path);
  auto plan = parquet_scan::MakeScan(file, RuntimeAccess::Ledger(RuntimeAccess::Bind(session)));
  file->planned = true;
  return QueryAccess::Make(session, std::make_shared<Input>(std::move(plan)));
}
}  // namespace probe
