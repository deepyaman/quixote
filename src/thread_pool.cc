// SPDX-License-Identifier: MIT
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
#ifndef _WIN32
#include <unistd.h>
#endif

namespace quixote::detail {
namespace {
using Task = std::function<void()>;
using ReadyCount = std::atomic<std::size_t>;

struct alignas(64) TaskQueue {
  // The ring offset is at most one capacity past first.
  std::size_t Slot(std::size_t offset) const noexcept {
    const auto index = first + offset;
    return index < slots.size() ? index : index - slots.size();
  }

  bool Push(Task& task, ReadyCount& ready) {
    std::lock_guard lock(mutex);
    const auto size = count.load(std::memory_order_relaxed);
    if (size == slots.size()) return false;
    slots[Slot(size)].swap(task);
    count.store(size + 1, std::memory_order_release);
    // Count the task before unlocking so a thief cannot remove it first.
    ready.fetch_add(1, std::memory_order_seq_cst);
    return true;
  }

  bool Pop(Task& task, bool prefer_newest, ReadyCount& ready) {
    if (!count.load(std::memory_order_acquire)) return false;
    std::lock_guard lock(mutex);
    const auto size = count.load(std::memory_order_relaxed);
    if (!size) return false;
    // After the owner passes older work, the next pop must serve the oldest.
    const bool newest = prefer_newest && !oldest_due;
    const auto index = newest ? Slot(size - 1) : first;
    task.swap(slots[index]);
    if (!newest) first = Slot(1);
    oldest_due = newest && size > 1;
    ready.fetch_sub(1, std::memory_order_relaxed);
    count.store(size - 1, std::memory_order_release);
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
  explicit ThreadPool(std::size_t count)
      : locals_(count), workers_(std::make_unique<std::vector<std::thread>>()) {
    if (count == 0) throw std::invalid_argument("pool capacity must be positive");
    injection_.slots.resize(count);
    for (auto& queue : locals_) queue.slots.resize(std::min<std::size_t>(4, count));
    workers_->reserve(count);
    try {
      for (std::size_t i = 0; i < count; ++i) workers_->emplace_back([this, i] { Run(i); });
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
    const bool local = IsWorker() && locals_[worker_index_].Push(task, ready_);
    if (!local) injection_.Push(task, ready_);
    if (parked_.load(std::memory_order_seq_cst)) {
      // Injection already held the wait mutex during publication. For a
      // local push, let a worker between its last check and wait finish
      // entering the condition variable before we signal it.
      if (local) {
        std::lock_guard lock(injection_.mutex);
      }
      if (ready_.load(std::memory_order_relaxed)) wake_->notify_one();
    }
    return true;
  }
  std::size_t capacity() const noexcept override { return locals_.size(); }
  std::size_t metadata_bytes() const noexcept override {
    return sizeof(*this) + injection_.slots.capacity() * sizeof(Task) +
           locals_.capacity() * sizeof(TaskQueue) +
           locals_.size() * locals_.front().slots.capacity() * sizeof(Task) +
           (workers_ ? workers_->capacity() * sizeof(std::thread) : 0);
  }
  bool CanContinueInPlace(std::size_t runtime_queued = 0) const noexcept override {
    return (queued_.load(std::memory_order_acquire) & ~closed_bit) <= runtime_queued;
  }
  bool IsWorker() const noexcept override { return current_ == this; }
  void Drain() override {
    if (IsWorker()) throw std::logic_error("a pool worker cannot drain itself");
    for (auto n = outstanding_.load(); n; n = outstanding_.load()) outstanding_.wait(n);
  }
  void Close() override {
#ifndef _WIN32
    // A forked child does not inherit the parent's worker threads. Abandon
    // their handles and the condition variable with its parent waiters.
    if (getpid() != owner_pid_) {
      (void)workers_.release();
      (void)wake_.release();
      return;
    }
#endif
    if (IsWorker()) throw std::logic_error("a pool worker cannot close itself");
    std::call_once(close_, [&] {
      if (queued_.fetch_or(closed_bit) == 0) StopWorkers();
      for (auto& worker : *workers_) worker.join();
    });
  }
 private:
  // queued_ includes submissions still publishing their task. Only Close on an
  // empty pool or the last pop after Close can replace the count permanently.
  void StopWorkers() {
    {
      std::lock_guard lock(injection_.mutex);
      ready_.store(closed_bit, std::memory_order_release);
    }
    wake_->notify_all();
  }

  struct WorkerSchedule {
    std::size_t index;
    std::size_t last_peer;
    unsigned nonsteal_pops = 0;
    bool local_first = false;
  };

  bool TakeLocalOrExternal(WorkerSchedule& worker, Task& task) {
    auto& local = locals_[worker.index];
    auto& first = worker.local_first ? local : injection_;
    auto& second = worker.local_first ? injection_ : local;
    // Alternate when both queues have work. A reserved local turn serves its oldest task.
    if (first.Pop(task, false, ready_)) {
      worker.local_first = !worker.local_first;
      return true;
    }
    return second.Pop(task, !worker.local_first, ready_);
  }

  bool Steal(WorkerSchedule& worker, Task& task, std::size_t attempts) {
    const auto next = [size = locals_.size()](std::size_t index) {
      return index + 1 == size ? std::size_t{0} : index + 1;
    };
    for (std::size_t i = 0; i < attempts; ++i) {
      worker.last_peer = next(worker.last_peer);
      if (worker.last_peer == worker.index) worker.last_peer = next(worker.index);
      if (locals_[worker.last_peer].Pop(task, false, ready_)) return true;
    }
    return false;
  }

  bool Take(WorkerSchedule& worker, Task& task) {
    const auto peers = locals_.size() - 1;
    // Busy workers probe one peer per interval. Idle workers try every peer
    // before parking. Both advance the same cursor on hits and misses.
    constexpr unsigned peer_interval = 16;
    if (worker.nonsteal_pops == peer_interval) {
      worker.nonsteal_pops = 0;
      if (peers) Steal(worker, task, 1);
    }
    if (!task) {
      if (TakeLocalOrExternal(worker, task)) {
        ++worker.nonsteal_pops;
      } else {
        if (!Steal(worker, task, peers)) return false;
        worker.nonsteal_pops = 0;
      }
    }
    if (queued_.fetch_sub(1, std::memory_order_acq_rel) == closed_bit + 1) StopWorkers();
    return true;
  }

  void Run(std::size_t index) noexcept {
    current_ = this;
    worker_index_ = index;
    WorkerSchedule schedule{index, index};
    for (;;) {
      const auto ready = ready_.load(std::memory_order_acquire);
      if (ready == closed_bit) break;
      if (!ready) {
        std::unique_lock lock(injection_.mutex);
        // Pair with the local producer's publish-then-check above. Either
        // it sees a parked worker or we see its work before sleeping.
        ++parked_;
        wake_->wait(lock, [&] { return ready_.load(std::memory_order_seq_cst) != 0; });
        --parked_;
        continue;
      }
      Task task;
      if (!Take(schedule, task)) continue;
      QUIXOTE_TRACE(task_trace::WorkerScope trace_worker;)
      task();
      QUIXOTE_TRACE(task_trace::Mark(task_trace::Kind::body_end);)
      task = {};
      QUIXOTE_TRACE(task_trace::Mark(task_trace::Kind::captures_released);)
      if (outstanding_.fetch_sub(1) == 1) outstanding_.notify_all();
    }
    current_ = nullptr;
  }

  static constexpr auto closed_bit = std::size_t{1} << (std::numeric_limits<std::size_t>::digits - 1);
  static thread_local ThreadPool* current_;
  static thread_local std::size_t worker_index_;
  std::vector<TaskQueue> locals_;
  TaskQueue injection_;
  std::unique_ptr<std::vector<std::thread>> workers_;
#ifndef _WIN32
  pid_t owner_pid_ = getpid();
#endif
  alignas(64) std::atomic<std::size_t> queued_{0}, outstanding_{0};
  alignas(64) ReadyCount ready_{0};
  alignas(64) std::atomic<std::size_t> parked_{0};
  std::unique_ptr<std::condition_variable> wake_ = std::make_unique<std::condition_variable>();
  std::once_flag close_;
};
thread_local ThreadPool* ThreadPool::current_ = nullptr;
thread_local std::size_t ThreadPool::worker_index_ = 0;
}  // namespace
std::unique_ptr<Executor> MakeThreadPool(std::size_t workers) {
  return std::make_unique<ThreadPool>(workers);
}
}  // namespace quixote::detail
