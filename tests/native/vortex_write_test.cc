// SPDX-License-Identifier: MIT
// WriteVortex publishes a complete file or nothing, charges the batch in flight
// to the writing query, and never lets a later scan see a replaced file's footer.
#include "quixote/vortex.h"
#ifdef QUIXOTE_TEST_PARQUET
#include "quixote/parquet.h"
#endif
#include "runtime_factory.h"
#include "vortex_fixture.h"
#include <fstream>
#include <iostream>
#include <iterator>
#include <thread>
#include <atomic>
#include <condition_variable>
#include <mutex>

namespace {
using namespace quixote;
using namespace vortex_test;

std::string FileBytes(const std::string& path) {
  std::ifstream input(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(input), {}};
}

bool OnlyFile(const TempDir& dir, const std::string& name) {
  std::size_t count = 0;
  bool found = false;
  for (const auto& entry : std::filesystem::directory_iterator(dir.path())) {
    ++count;
    found |= entry.path().filename() == name;
  }
  return (name.empty() && count == 0) || (found && count == 1);
}

void RoundTripThroughQuery(const Session& s) {
  TempDir dir;
  const auto path = dir.File("round.vortex");
  const auto id = Col("id");
  const auto source = Ids(s, 3001).Select({
      id,
      NullEveryTenth(id.Cast(Type::Int32), Type::Int32).Alias("i32"),
      NullEveryTenth(id.Cast(Type::Float64).Divide(Lit(8.0)), Type::Float64).Alias("f64"),
      NullEveryTenth(id.Cast(Type::Utf8), Type::Utf8).Alias("text"),
      NullEveryTenth(id.Modulo(Lit(int64_t{2})).Equal(Lit(int64_t{0})), Type::Boolean).Alias("even"),
      NullEveryTenth(Day(id), Type::Date32).Alias("day"),
      NullEveryTenth(id.Cast(Type::Decimal128(12, 3)), Type::Decimal128(12, 3)).Alias("amount"),
  });
  WriteVortex(source, path);
  CHECK(OnlyFile(dir, "round.vortex"));
  const auto read = ScanVortex(s, path);
  CHECK(read.schema().fields.size() == 7);
  CHECK(SameRows(read, source));
  CHECK(Int64s(read.Collect(), 0).back() == Cell{3000});
}

void ExistingTargetWithoutOverwriteFails(const Session& s) {
  TempDir dir;
  const auto path = dir.File("exists.vortex");
  WriteVortex(Ids(s, 10), path);
  const auto before = FileBytes(path);
  ExpectThrows([&] { WriteVortex(Ids(s, 20), path); }, ErrorCode::IO, "already exists");
  CHECK(FileBytes(path) == before);
  CHECK(OnlyFile(dir, "exists.vortex"));
}

void OverwriteThenRescanSeesNewFile(const Session& s) {
  TempDir dir;
  const auto path = dir.File("replace.vortex");
  WriteVortex(Ids(s, 4).Select({Col("id").Alias("a")}), path);
  const auto first = ScanVortex(s, path);
  CHECK(first.schema().fields.size() == 1 && first.schema().fields[0].name == "a");
  CHECK(Int64s(first.Collect(), 0) == (std::vector<Cell>{0, 1, 2, 3}));
  WriteVortex(Ids(s, 2, 7).Select({Col("id").Cast(Type::Utf8).Alias("b")}), path, {.overwrite = true});
  const auto second = ScanVortex(s, path);
  CHECK(second.schema().fields.size() == 1 && second.schema().fields[0].name == "b");
  CHECK(second.schema().fields[0].type == Type::Utf8);
  CHECK(Strings(second.Collect(), 0) == (std::vector<std::optional<std::string>>{"7", "8"}));
}

void FailureLeavesNoFile(const Session& s) {
  TempDir dir;
  const auto path = dir.File("failed.vortex");
  const auto id = Col("id");
  // Row 150000 holds text that cannot be cast back to an integer.
  const auto text = IfElse(id.Equal(Lit(int64_t{150000})), LitUtf8("not a number"), id.Cast(Type::Utf8));
  const auto failing = Ids(s, 200000).Select({id, text.Cast(Type::Int64).Alias("parsed")});
  bool threw = false;
  try {
    WriteVortex(failing, path);
  } catch (const EngineError& e) {
    threw = e.code() != ErrorCode::IO;  // The query's own error, not a Vortex one.
  }
  CHECK(threw);
  CHECK(OnlyFile(dir, ""));
}

// Produces one batch, then blocks until the query cancels it.
class PausingSource final : public BatchSource {
 public:
  explicit PausingSource(Table first) : first_(std::move(first)) {}
  const Schema& schema() const override { return first_.schema(); }
  std::optional<Batch> Next() override {
    std::unique_lock lock(mutex_);
    if (calls_++ == 0) return first_.batches()[0];
    paused_ = true;
    changed_.notify_all();
    changed_.wait(lock, [&] { return released_; });
    throw EngineError(ErrorCode::Cancelled, "source cancelled");
  }
  void RequestCancel() noexcept override {
    std::lock_guard lock(mutex_);
    released_ = true;
    changed_.notify_all();
  }
  void WaitPaused() {
    std::unique_lock lock(mutex_);
    changed_.wait(lock, [&] { return paused_; });
  }

 private:
  Table first_;
  std::mutex mutex_;
  std::condition_variable changed_;
  int calls_ = 0;
  bool paused_ = false, released_ = false;
};

void CancelLeavesNoFile() {
  TempDir dir;
  auto runtime = MakeTestRuntime({2, 1, 64 << 20});
  Session session(runtime, 32 << 20);
  const auto path = dir.File("cancelled.vortex");
  auto source = std::make_shared<PausingSource>(Ids(session, 1000).Collect());
  bool cancelled = false;
  std::thread writer([&] {
    try {
      WriteVortex(session.FromSource(source), path);
    } catch (const EngineError& e) {
      cancelled = e.code() == ErrorCode::Cancelled;
    }
  });
  source->WaitPaused();
  session.Cancel();
  writer.join();
  CHECK(cancelled);
  CHECK(OnlyFile(dir, ""));
  CHECK(runtime->stats().active_reserved_bytes == 0 && runtime->stats().working_live_bytes == 0);
}

void SmallBudget() {
  TempDir dir;
  auto runtime = MakeTestRuntime({2, 1, 64 << 20});
  Session session(runtime, 32 << 10);
  const auto path = dir.File("budget.vortex");
  ExpectThrows([&] { WriteVortex(Ids(session, 50000).Select({Col("id").Cast(Type::Utf8).Alias("t")}), path); },
               ErrorCode::ResourceLimit);
  CHECK(OnlyFile(dir, ""));
}
#ifdef QUIXOTE_TEST_PARQUET
// A Parquet scan feeding a sink keeps small decimals in private 8-byte storage;
// the Vortex writer must publish them as decimal128.
void ParquetDecimalsToVortex(const Session& s) {
  TempDir dir;
  const auto parquet = dir.File("prices.parquet"), vortex = dir.File("prices.vortex");
  const auto source = Ids(s, 2000).Select({
      Col("id"), NullEveryTenth(Col("id").Cast(Type::Decimal128(12, 2)), Type::Decimal128(12, 2)).Alias("price")});
  WriteParquet(source, parquet);
  WriteVortex(ScanParquet(s, parquet), vortex);
  const auto read = ScanVortex(s, vortex);
  CHECK(read.schema().fields[1].type == Type::Decimal128(12, 2));
  CHECK(SameRows(read, source));
}
#endif
}  // namespace

int main() {
  auto runtime = MakeTestRuntime({4, 2, 512 << 20});
  Session session(runtime, 256 << 20);
  RoundTripThroughQuery(session);
  ExistingTargetWithoutOverwriteFails(session);
  OverwriteThenRescanSeesNewFile(session);
  FailureLeavesNoFile(session);
  CancelLeavesNoFile();
  SmallBudget();
#ifdef QUIXOTE_TEST_PARQUET
  ParquetDecimalsToVortex(session);
#endif
  std::cout << "vortex write tests passed\n";
}
