// SPDX-License-Identifier: Apache-2.0
#include "executor.h"
#include "task_trace.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

namespace quixote::detail {
namespace {
using Task = std::function<void()>;

struct alignas(64) TaskQueue {
  bool Push(Task& task) {
    std::lock_guard lock(mutex);
    const auto size = count.load(std::memory_order_relaxed);
    if (size == slots.size()) return false;
    slots[(first + size) % slots.size()].swap(task);
    count.store(size + 1, std::memory_order_release);
    return true;
  }

  bool Pop(Task& task, bool prefer_newest, bool parking) {
    if (!parking && !count.load(std::memory_order_acquire)) return false;
    std::lock_guard lock(mutex);
    const auto size = count.load(std::memory_order_relaxed);
    if (!size) return false;
    // After the owner passes older work, the next pop must serve the oldest.
    const bool newest = prefer_newest && !oldest_due;
    const auto index = newest ? (first + size - 1) % slots.size() : first;
    task.swap(slots[index]);
    if (!newest) first = (first + 1) % slots.size();
    oldest_due = newest && size > 1;
    count.store(size - 1, std::memory_order_relaxed);
    return true;
  }

  std::mutex mutex;
  std::atomic<std::size_t> count{0};
  std::size_t first = 0;
  bool oldest_due = false;
  std::vector<Task> slots;
};

class ThreadPool final : public Executor {
 public:
  explicit ThreadPool(std::size_t count) : locals_(count) {
    if (count == 0) throw std::invalid_argument("pool capacity must be positive");
    injection_.slots.resize(count);
    for (auto& queue : locals_) queue.slots.resize(std::min<std::size_t>(4, count));
    workers_.reserve(count);
    try {
      for (std::size_t i = 0; i < count; ++i) workers_.emplace_back([this, i] { Run(i); });
    } catch (...) {
      Close();
      throw;
    }
  }
  ~ThreadPool() override { Close(); }

  bool Submit(Task task) override {
    if (!task) return false;
    auto queued = queued_.load();
    do {
      if (queued >= capacity()) return false;
    } while (!queued_.compare_exchange_weak(queued, queued + 1));
    outstanding_.fetch_add(1);
    // A global slot is already reserved. A full local deque can always spill
    // into the injection queue, which holds the pool's entire queued capacity.
    if (!IsWorker() || !locals_[worker_index_].Push(task)) injection_.Push(task);
    if (parked_.load()) {
      std::lock_guard lock(park_mutex_);
      ready_.notify_one();
    }
    return true;
  }
  std::size_t capacity() const noexcept override { return locals_.size(); }
  std::size_t metadata_bytes() const noexcept override {
    return sizeof(*this) + injection_.slots.capacity() * sizeof(Task) +
           locals_.capacity() * sizeof(TaskQueue) +
           locals_.size() * locals_.front().slots.capacity() * sizeof(Task) +
           workers_.capacity() * sizeof(workers_[0]);
  }
  bool OwnsWorkers() const noexcept override { return true; }
  bool IsWorker() const noexcept override { return current_ == this; }
  void Drain() override {
    if (IsWorker()) throw std::logic_error("a pool worker cannot drain itself");
    for (auto n = outstanding_.load(); n; n = outstanding_.load()) outstanding_.wait(n);
  }
  void Close() override {
    if (IsWorker()) throw std::logic_error("a pool worker cannot close itself");
    std::call_once(close_, [&] {
      {
        std::lock_guard lock(park_mutex_);
        queued_.fetch_or(closed_bit);
        ready_.notify_all();
      }
      for (auto& worker : workers_) worker.join();
    });
  }
 private:
  bool Take(std::size_t index, Task& task, bool& local_first, bool parking = false) {
    if (!(queued_.load() & ~closed_bit)) return false;
    auto& local = locals_[index];
    auto& first = local_first ? local : injection_;
    auto& second = local_first ? injection_ : local;
    // Alternate when both queues have work. A reserved local turn serves its oldest task.
    if (first.Pop(task, false, parking)) {
      local_first = !local_first;
    } else if (!second.Pop(task, !local_first, parking)) {
      for (std::size_t i = 1; i < locals_.size(); ++i) {
        if (locals_[(index + i) % locals_.size()].Pop(task, false, parking)) break;
      }
      if (!task) return false;
    }
    queued_.fetch_sub(1);
    return true;
  }

  void Run(std::size_t index) noexcept {
    current_ = this;
    worker_index_ = index;
    bool just_ran = false;
    bool local_first = false;
    for (;;) {
      Task task;
      if (!Take(index, task, local_first) && just_ran) {
        std::this_thread::yield();
        Take(index, task, local_first);
      }
      if (!task) {
        std::unique_lock lock(park_mutex_);
        ++parked_;
        // Recheck every queue under its lock before parking so an enqueue
        // that observed no sleepers cannot be missed.
        ready_.wait(lock, [&] { return Take(index, task, local_first, true) || (queued_.load() & closed_bit); });
        --parked_;
        if (!task) {
          if (queued_.load() == closed_bit) break;
          continue;
        }
      }
      QUIXOTE_TRACE(task_trace::WorkerScope trace_worker;)
      task();
      QUIXOTE_TRACE(task_trace::Mark(task_trace::Kind::body_end);)
      task = {};
      QUIXOTE_TRACE(task_trace::Mark(task_trace::Kind::captures_released);)
      if (outstanding_.fetch_sub(1) == 1) outstanding_.notify_all();
      just_ran = true;
    }
    current_ = nullptr;
  }

  static constexpr auto closed_bit = std::size_t{1} << (std::numeric_limits<std::size_t>::digits - 1);
  static thread_local ThreadPool* current_;
  static thread_local std::size_t worker_index_;
  std::vector<TaskQueue> locals_;
  TaskQueue injection_;
  std::vector<std::thread> workers_;
  alignas(64) std::atomic<std::size_t> queued_{0}, outstanding_{0};
  alignas(64) std::atomic<std::size_t> parked_{0};
  std::mutex park_mutex_;
  std::condition_variable ready_;
  std::once_flag close_;
};
thread_local ThreadPool* ThreadPool::current_ = nullptr;
thread_local std::size_t ThreadPool::worker_index_ = 0;
}  // namespace
std::unique_ptr<Executor> MakeThreadPool(std::size_t workers) {
  return std::make_unique<ThreadPool>(workers);
}
}  // namespace quixote::detail
