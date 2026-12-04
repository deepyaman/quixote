// SPDX-License-Identifier: MIT
#include "executor.h"
#include "task_trace.h"

#include <condition_variable>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace quixote::detail {
namespace {
class ThreadPool final : public Executor {
 public:
  explicit ThreadPool(std::size_t count) : queue_(count) {
    if (count == 0) throw std::invalid_argument("pool capacity must be positive");
    workers_.reserve(count);
    try {
      for (std::size_t i = 0; i < count; ++i) workers_.emplace_back([this] { Run(); });
    } catch (...) {
      Close();
      throw;
    }
  }
  ~ThreadPool() override { Close(); }

  bool Submit(std::function<void()> task) override {
    {
      std::lock_guard lock(mutex_);
      if (closed_ || count_ == queue_.size() || !task) return false;
      queue_[(head_ + count_) % queue_.size()] = std::move(task);
      ++count_;
    }
    ready_.notify_one();
    return true;
  }
  bool TryRunBorrowed(void (*task)(void*) noexcept, void* state) override {
    {
      std::lock_guard lock(mutex_);
      if (closed_ || count_ || !task) return false;
      ++active_;
    }
    auto* previous = std::exchange(current_, this);
    QUIXOTE_TRACE(task_trace::WorkerScope trace_worker;)
    task(state);
    QUIXOTE_TRACE(task_trace::Mark(task_trace::Kind::body_end);
                  task_trace::Mark(task_trace::Kind::captures_released);)
    current_ = previous;
    {
      std::lock_guard lock(mutex_);
      --active_;
      if (active_ == 0 && count_ == 0) idle_.notify_all();
    }
    return true;
  }
  std::size_t capacity() const noexcept override { return queue_.size(); }
  std::size_t metadata_bytes() const noexcept override {
    return sizeof(*this) + queue_.size() * sizeof(queue_[0]) +
           workers_.capacity() * sizeof(workers_[0]);
  }
  bool IsWorker() const noexcept override { return current_ == this; }
  void Drain() override {
    if (IsWorker()) throw std::logic_error("a pool worker cannot drain itself");
    std::unique_lock lock(mutex_);
    idle_.wait(lock, [&] { return count_ == 0 && active_ == 0; });
  }
  void Close() override {
    if (IsWorker()) throw std::logic_error("a pool worker cannot close itself");
    std::call_once(close_, [&] {
      {
        std::lock_guard lock(mutex_);
        closed_ = true;
        ready_.notify_all();
      }
      for (auto& worker : workers_) worker.join();
      std::unique_lock lock(mutex_);
      idle_.wait(lock, [&] { return active_ == 0; });
    });
  }
 private:
  void Run() noexcept {
    current_ = this;
    for (;;) {
      std::function<void()> task;
      {
        std::unique_lock lock(mutex_);
        ready_.wait(lock, [&] { return closed_ || count_ != 0; });
        if (count_ == 0) break;
        // A moved-from small std::function can retain captured owners.
        task.swap(queue_[head_]);
        head_ = (head_ + 1) % queue_.size();
        --count_;
        ++active_;
      }
      // Query wrappers catch failures; escaping this task boundary is a bug.
      QUIXOTE_TRACE(task_trace::WorkerScope trace_worker;)
      task();
      QUIXOTE_TRACE(task_trace::Mark(task_trace::Kind::body_end);)
      task = {};
      QUIXOTE_TRACE(task_trace::Mark(task_trace::Kind::captures_released);)
      {
        std::lock_guard lock(mutex_);
        --active_;
        if (active_ == 0 && count_ == 0) idle_.notify_all();
      }
    }
    current_ = nullptr;
  }
  static thread_local ThreadPool* current_;
  std::mutex mutex_;
  std::condition_variable ready_, idle_;
  std::once_flag close_;
  std::vector<std::function<void()>> queue_;
  std::vector<std::thread> workers_;
  std::size_t head_ = 0, count_ = 0, active_ = 0;
  bool closed_ = false;
};
thread_local ThreadPool* ThreadPool::current_ = nullptr;
}  // namespace
std::unique_ptr<Executor> MakeThreadPool(std::size_t workers) {
  return std::make_unique<ThreadPool>(workers);
}
}  // namespace quixote::detail
