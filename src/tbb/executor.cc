// SPDX-License-Identifier: MIT
#include "tbb/executor.h"

#include <condition_variable>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>
#include <oneapi/tbb/task_arena.h>
#include <oneapi/tbb/version.h>

#include "quixote/error.h"
#include "quixote/tbb.h"
#include "runtime.h"
#include "task_trace.h"

namespace quixote::detail {
namespace {
int ArenaCapacity(std::size_t workers) {
  if (workers == 0 || workers > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
    throw EngineError(ErrorCode::Invalid, "TBB CPU capacity must fit a positive int");
  }
  const int loaded = TBB_runtime_interface_version();
  if (loaded < TBB_INTERFACE_VERSION || loaded / 1000 != TBB_INTERFACE_VERSION_MAJOR) {
    throw EngineError(ErrorCode::NotImplemented,
        "incompatible oneTBB runtime " + std::string(TBB_runtime_version()) +
        " (interface " + std::to_string(loaded) + "); need interface >= " +
        std::to_string(TBB_INTERFACE_VERSION) + " with major " +
        std::to_string(TBB_INTERFACE_VERSION_MAJOR));
  }
  return static_cast<int>(workers);
}

class TbbExecutor final : public Executor {
 public:
  explicit TbbExecutor(std::size_t workers)
      : workers_(workers), arena_(ArenaCapacity(workers), 0) {
    arena_.initialize();
  }
  ~TbbExecutor() override { Close(); }

  bool Submit(std::function<void()> task) override {
    std::lock_guard lock(mutex_);
    if (closed_ || !task || pending_ == 2 * workers_) return false;
    ++pending_;
    try {
      arena_.enqueue(Work{this, std::move(task)});
    } catch (...) {
      if (--pending_ == 0) idle_.notify_all();
      throw;
    }
    return true;
  }
  std::size_t capacity() const noexcept override { return workers_; }
  std::size_t metadata_bytes() const noexcept override { return sizeof(*this); }
  bool IsWorker() const noexcept override { return current_ == this; }
  void Drain() override {
    CheckExternal();
    std::unique_lock lock(mutex_);
    idle_.wait(lock, [&] { return pending_ == 0; });
  }
  void Close() override {
    CheckExternal();
    std::call_once(close_, [&] {
      std::unique_lock lock(mutex_);
      closed_ = true;
      idle_.wait(lock, [&] { return pending_ == 0; });
    });
  }

 private:
  struct Work {
    TbbExecutor* executor;
    mutable std::function<void()> body;
    void operator()() const noexcept {
      auto* previous = std::exchange(current_, executor);
      QUIXOTE_TRACE(task_trace::WorkerScope trace_worker;)
      // Query wrappers catch failures; escaping this task boundary is a bug.
      body();
      QUIXOTE_TRACE(task_trace::Mark(task_trace::Kind::body_end);)
      body = {};
      QUIXOTE_TRACE(task_trace::Mark(task_trace::Kind::captures_released);)
      current_ = previous;
      // No executor access after this: an external Close may now destroy it.
      executor->Settle();
    }
  };
  void CheckExternal() const {
    if (IsWorker()) throw std::logic_error("a TBB worker cannot drain or close itself");
  }
  void Settle() noexcept {
    std::lock_guard lock(mutex_);
    if (--pending_ == 0) idle_.notify_all();
  }
  static thread_local TbbExecutor* current_;
  const std::size_t workers_;
  std::mutex mutex_;
  std::condition_variable idle_;
  std::once_flag close_;
  std::size_t pending_ = 0;
  bool closed_ = false;
  oneapi::tbb::task_arena arena_;
};
thread_local TbbExecutor* TbbExecutor::current_ = nullptr;
}  // namespace

std::unique_ptr<Executor> MakeTbbExecutor(std::size_t workers) {
  return std::make_unique<TbbExecutor>(workers);
}
}  // namespace quixote::detail

namespace quixote {
std::shared_ptr<Runtime> MakeTbbRuntime(RuntimeOptions options) {
  return detail::RuntimeAccess::Make(options, detail::MakeTbbExecutor);
}
}  // namespace quixote
