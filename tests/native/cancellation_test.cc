// SPDX-License-Identifier: MIT
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <thread>

#include "array_fixture.h"
#include "runtime_factory.h"
#include "quixote/error.h"
#include "quixote/query.h"

using namespace quixote;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
constexpr uint64_t Limit = 1024 * 1024;

// The source owns the foreign-call boundary; cancellation cannot force Next out.
class Source final : public BatchSource {
 public:
  Source(Batch batch, bool block) : batch_(std::move(batch)), block_(block) {}
  const Schema& schema() const override { return batch_.schema(); }
  std::optional<Batch> Next() override {
    std::unique_lock lock(mutex_);
    ++calls_;
    entered_ = true;
    changed_.notify_all();
    if (block_) changed_.wait(lock, [&] { return released_; });
    return batch_;
  }
  void RequestCancel() noexcept override {
    std::lock_guard lock(mutex_);
    ++cancels_;
    cancelled_at_ = Clock::now();
    changed_.notify_all();
  }
  void Release() {
    std::lock_guard lock(mutex_);
    released_at_ = Clock::now();
    released_ = true;
    changed_.notify_all();
  }
  bool Wait(bool cancel) {
    std::unique_lock lock(mutex_);
    return changed_.wait_for(lock, 5s, [&] { return cancel ? cancels_ != 0 : entered_; });
  }
  int calls() { std::lock_guard lock(mutex_); return calls_; }
  int cancels() { std::lock_guard lock(mutex_); return cancels_; }
  Clock::time_point cancelled_at() { std::lock_guard lock(mutex_); return cancelled_at_; }
  Clock::time_point released_at() { std::lock_guard lock(mutex_); return released_at_; }
 private:
  Batch batch_;
  bool block_, entered_ = false, released_ = false;
  int calls_ = 0, cancels_ = 0;
  Clock::time_point cancelled_at_{}, released_at_{};
  std::mutex mutex_;
  std::condition_variable changed_;
};

struct ReleaseOnExit {
  std::shared_ptr<Source> source;
  ~ReleaseOnExit() { source->Release(); }
};
struct Sample {
  std::string stage;
  double request_us, drain_us, hook_us, release_us, after_release_us;
};
double Micros(Clock::time_point end, Clock::time_point begin) {
  return std::chrono::duration<double, std::micro>(end - begin).count();
}
void Cancelled(ResultStream& stream) {
  bool cancelled = false;
  try { (void)stream.Next(); }
  catch (const EngineError& error) { cancelled = error.code() == ErrorCode::Cancelled; }
  CHECK(cancelled);
  stream.Close();
}
void Drained(const std::shared_ptr<Runtime>& runtime, uint64_t reserved = 0) {
  CHECK(runtime->stats().active_reserved_bytes == reserved);
  CHECK(runtime->stats().working_live_bytes == 0);
}

Sample Admission(const std::shared_ptr<Runtime>& runtime, const Batch& input) {
  Session blocker(runtime, Limit), victim(runtime, Limit);
  auto busy = std::make_shared<Source>(input, true);
  auto first = blocker.FromSource(busy).Stream();
  ReleaseOnExit release{busy};
  CHECK(busy->Wait(false));
  CHECK(runtime->stats().active_reserved_bytes == Limit);
  auto queued = std::make_shared<Source>(input, false);
  auto stream = victim.FromSource(queued).Stream();
  CHECK(!stream.WaitFor(0ms) && queued->calls() == 0);
  const auto start = Clock::now();
  victim.Cancel();
  const auto request = Clock::now();
  Cancelled(stream);
  const auto end = Clock::now();
  CHECK(queued->calls() == 0 && queued->cancels() == 0);
  CHECK(runtime->stats().active_reserved_bytes == Limit);
  blocker.Cancel();
  busy->Release();
  Cancelled(first);
  Drained(runtime);
  return {"admission", Micros(request, start), Micros(end, start), -1, -1, -1};
}

Sample Output(const std::shared_ptr<Runtime>& runtime, const Batch& input) {
  Session session(runtime, Limit);
  auto source = std::make_shared<Source>(input, false);
  auto stream = session.FromSource(source).Select({Col("x").Add(Lit(int64_t{1}))}).Stream();
  auto retained = stream.Next();
  CHECK(retained && retained->num_rows() == input.num_rows());
  CHECK(stream.WaitFor(5s));  // The next output waits for its consumer.
  const auto held = runtime->stats().held_bytes;
  CHECK(held > 0 && runtime->stats().active_reserved_bytes == Limit);
  const auto start = Clock::now();
  session.Cancel();
  const auto request = Clock::now();
  Cancelled(stream);
  const auto end = Clock::now();
  CHECK(source->cancels() == 1 && source->cancelled_at() >= start);
  Drained(runtime);
  CHECK(runtime->stats().held_bytes == held);
  const auto values = Values(Table::FromBatches(retained->schema(), {*retained}));
  CHECK(values.size() == input.num_rows());
  CHECK(std::all_of(values.begin(), values.end(), [](Cell value) { return value == 8; }));
  retained.reset();
  CHECK(runtime->stats().held_bytes == 0);
  CHECK(Values(session.FromTable(Table::FromBatches(input.schema(), {input}))
      .Select({Col("x").Add(Lit(int64_t{1}))}).Collect()) == std::vector<Cell>(4096, 8));
  return {"output", Micros(request, start), Micros(end, start),
      Micros(source->cancelled_at(), start), -1, -1};
}

Sample IO(const std::shared_ptr<Runtime>& runtime, const Batch& input,
          std::chrono::milliseconds delay) {
  Session session(runtime, Limit);
  auto source = std::make_shared<Source>(input, true);
  auto stream = session.FromSource(source).Stream();
  ReleaseOnExit release{source};
  CHECK(source->Wait(false));
  std::atomic<bool> notified{false};
  std::jthread consumer([&] {
    notified = source->Wait(true);
    if (notified) std::this_thread::sleep_for(delay);
    source->Release();
  });
  const auto start = Clock::now();
  session.Cancel();
  const auto request = Clock::now();
  Cancelled(stream);
  const auto end = Clock::now();
  consumer.join();
  CHECK(notified && source->calls() == 1 && source->cancels() == 1);
  CHECK(source->cancelled_at() >= start && source->released_at() >= source->cancelled_at());
  CHECK(end >= source->released_at());  // Returning early would leave accepted I/O alive.
  Drained(runtime);
  return {"io", Micros(request, start), Micros(end, start),
      Micros(source->cancelled_at(), start), Micros(source->released_at(), start),
      Micros(end, source->released_at())};
}

int main(int argc, char** argv) {
  const auto positive = [](const char* text) {
    std::size_t used = 0;
    const auto value = std::stoul(text, &used);
    CHECK(text[used] == '\0' && value > 0 && value <= 10000);
    return value;
  };
  CHECK(argc <= 4);
  const auto iterations = argc > 1 ? positive(argv[1]) : 4;
  const auto workers = argc > 2 ? positive(argv[2]) : 1;
  const auto delay = std::chrono::milliseconds(argc > 3 ? positive(argv[3]) : 2);
  auto runtime = MakeTestRuntime({workers, 1, Limit});
  const Schema schema{{{"x", Type::Int64, false, {}}}, {}};
  const auto input = FixtureBatch(schema, {std::vector<Cell>(4096, 7)});
  std::vector<Sample> samples;
  for (std::size_t i = 0; i < iterations; ++i) {
    samples.push_back(Admission(runtime, input));
    samples.push_back(Output(runtime, input));
    samples.push_back(IO(runtime, input, delay));
  }
  // Cancellation ends an execution, not its session or the shared runtime.
  Session retry(runtime, Limit);
  CHECK(Values(retry.FromTable(Table::FromBatches(schema, {input}))
      .Select({Col("x").Add(Lit(int64_t{1}))}).Collect()) == std::vector<Cell>(4096, 8));
  runtime->Close();
  Drained(runtime);
  CHECK(runtime->stats().held_bytes == 0);
  std::cout << std::setprecision(12) << "{\"workers\":" << workers
      << ",\"iterations\":" << iterations << ",\"io_delay_ms\":" << delay.count()
      << ",\"samples\":[";
  for (std::size_t i = 0; i < samples.size(); ++i) {
    const auto& s = samples[i];
    if (i) std::cout << ',';
    std::cout << "{\"stage\":\"" << s.stage << "\",\"request_us\":" << s.request_us
        << ",\"drain_us\":" << s.drain_us << ",\"hook_us\":" << s.hook_us
        << ",\"release_us\":" << s.release_us << ",\"after_release_us\":" << s.after_release_us << '}';
  }
  std::cout << "]}\n";
}
