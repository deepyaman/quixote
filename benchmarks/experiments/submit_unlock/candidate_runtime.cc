// SPDX-License-Identifier: MIT
#include "runtime.h"

#include <condition_variable>
#include <cstdlib>
#include <list>
#include <string>
#include <utility>

#include "batch.h"
#include "executor.h"
#include "quixote/error.h"
#include "task_trace.h"

namespace quixote::detail {

struct SessionState {
  SessionState(const std::shared_ptr<MemoryLedger>& ledger, uint64_t limit)
      : limit(limit), metadata(ledger, sizeof(SessionState)) {}
  uint64_t limit;
  bool closed = false;
  MetadataCharge metadata;
};

struct RuntimeState : MemoryObserver {
  struct ReadyQueue {
    using Link = QueryQueueLink QueryState::*;
    QueryState* first = nullptr;
    QueryState* last = nullptr;
    void Append(QueryState& query, Link member) noexcept {
      auto& link = query.*member;
      link.previous = last;
      link.next = nullptr;
      if (last) (last->*member).next = &query;
      else first = &query;
      last = &query;
    }
    void Remove(QueryState& query, Link member) noexcept {
      auto& link = query.*member;
      if (link.previous) (link.previous->*member).next = link.next;
      else first = link.next;
      if (link.next) (link.next->*member).previous = link.previous;
      else last = link.previous;
      link = {};
    }
  };

  RuntimeState(RuntimeOptions options, std::unique_ptr<Executor> cpu_executor)
      : options(options), ledger(std::make_shared<MemoryLedger>()),
        cpu(std::move(cpu_executor)), io(MakeThreadPool(options.io_threads)),
        metadata(ledger, sizeof(RuntimeState) + cpu->metadata_bytes() + io->metadata_bytes()) {}

  void CheckExternal() const {
    if (cpu->IsWorker() || io->IsWorker()) {
      throw EngineError(ErrorCode::Invalid, "blocking waits and close require an external thread");
    }
  }

  void RegisterLocked(const std::shared_ptr<QueryState>& query) {
    query->registry_position_ = queries.insert(queries.end(), query);
  }

  static bool CpuReady(const ExecutionContext& context) noexcept {
    return context.phase == ExecutionContext::Phase::Ready &&
           !context.io_pending && !context.io_running;
  }

  void RemoveCpu(QueryState& query) noexcept {
    if (query.cpu_queue_ == QueryState::CpuQueue::None) return;
    auto& queue = query.cpu_queue_ == QueryState::CpuQueue::Unassigned ? cpu_unassigned : cpu_assigned;
    queue.Remove(query, &QueryState::cpu_link_);
    query.cpu_queue_ = QueryState::CpuQueue::None;
  }

  void RefreshCpu(QueryState& query) noexcept {
    auto desired = QueryState::CpuQueue::None;
    if (!query.terminal_ && query.phase_ == QueryState::Phase::Active && query.cpu_ready_) {
      desired = query.cpu_running_ ? QueryState::CpuQueue::Assigned : QueryState::CpuQueue::Unassigned;
    }
    if (query.cpu_queue_ == desired) return;
    RemoveCpu(query);
    if (desired != QueryState::CpuQueue::None) {
      auto& queue = desired == QueryState::CpuQueue::Unassigned ? cpu_unassigned : cpu_assigned;
      queue.Append(query, &QueryState::cpu_link_);
      query.cpu_queue_ = desired;
    }
  }

  void RemoveIo(QueryState& query) noexcept {
    if (!query.io_queued_) return;
    io_ready.Remove(query, &QueryState::io_link_);
    query.io_queued_ = false;
  }

  void RefreshIo(QueryState& query) noexcept {
    const bool desired = !query.terminal_ && query.phase_ == QueryState::Phase::Active && query.io_ready_;
    if (query.io_queued_ == desired) return;
    RemoveIo(query);
    if (desired) {
      io_ready.Append(query, &QueryState::io_link_);
      query.io_queued_ = true;
    }
  }

  static void UpdateReadyCount(QueryState& query, bool before, bool after) noexcept {
    if (before == after) return;
    if (after) ++query.cpu_ready_;
    else --query.cpu_ready_;
  }

  void StopLocked(QueryState& query) noexcept {
    query.terminal_ = true;
    RemoveCpu(query);
    RemoveIo(query);
  }

  void FailLocked(QueryState& query, std::exception_ptr error) noexcept {
    if (query.phase_ == QueryState::Phase::Done || query.phase_ == QueryState::Phase::Finalizing) return;
    if (!query.error_) query.error_ = std::move(error);
    StopLocked(query);
    query.hook_needed_ = true;
  }

  void CancelLocked(QueryState& query) noexcept {
    try { throw EngineError(ErrorCode::Cancelled, "query cancelled"); }
    catch (...) { FailLocked(query, std::current_exception()); }
  }

  void AdmitLocked() noexcept {
    for (const auto& query : queries) {
      if (query->phase_ != QueryState::Phase::Admission || query->terminal_) continue;
      try {
        const auto stats = ledger->stats();
        const auto held_free = stats.held_bytes >= options.memory_limit ? 0 :
                               options.memory_limit - stats.held_bytes;
        if (query->limit_ > options.memory_limit) {
          throw EngineError(ErrorCode::ResourceLimit, "query budget exceeds runtime admission limit");
        }
        if (query->limit_ > held_free) {
          throw EngineError(ErrorCode::ResourceLimit,
              "caller-held results block admission: Q=" + std::to_string(query->limit_) +
              ", H=" + std::to_string(stats.held_bytes) + ", R=" +
              std::to_string(options.memory_limit) + "; release results and retry");
        }
        const auto free = stats.active_reserved_bytes >= held_free ? 0 :
                          held_free - stats.active_reserved_bytes;
        if (query->limit_ > free) continue;
        if (CheckedSize(query->context_count_, sizeof(ExecutionContext)) > query->limit_) {
          throw EngineError(ErrorCode::ResourceLimit, "context storage exceeds query budget");
        }
        query->budget_ = std::make_shared<QueryBudget>(ledger, query->limit_);
        query->context_resource_ = std::make_shared<BudgetResource>(query->budget_);
        query->contexts_.emplace(query->context_resource_.get());
        query->contexts_->reserve(query->context_count_);
        for (std::size_t i = 0; i < query->context_count_; ++i) {
          query->contexts_->emplace_back(query->prepared_);
        }
        query->phase_ = QueryState::Phase::Active;
        query->cpu_ready_ = query->context_count_;
        RefreshCpu(*query);
        QUIXOTE_TRACE(task_trace::Record(task_trace::Kind::query_admit, query.get());
          for (std::size_t i = 0; i < query->context_count_; ++i)
            task_trace::Record(task_trace::Kind::context_ready, query.get(), 0, (i << 1) | 1);)
      } catch (...) {
        FailLocked(*query, std::current_exception());
      }
    }
  }

  struct Completion {
    std::shared_ptr<QueryState> query;
    std::size_t context;
    bool cpu_task;
    InvokeResult result = InvokeResult::Cancelled;
    std::exception_ptr error;
    ~Completion() { query->runtime_->Complete(query, context, cpu_task, result, error); }
  };

  static void Run(const std::shared_ptr<QueryState>& query, std::size_t index,
                  bool cpu_task QUIXOTE_TRACE_CAPTURE(uint64_t trace_task)) noexcept {
    QUIXOTE_TRACE(task_trace::RuntimeScope trace_scope(query.get(), trace_task, (index << 1) | cpu_task);)
    Completion completion{query, index, cpu_task};
    try {
      std::function<void()> io_body;
      {
        std::lock_guard lock(query->runtime_->mutex);
        QUIXOTE_TRACE(task_trace::Mark(task_trace::Kind::entry_locked);)
        if (query->terminal_) return;
        if (!cpu_task) io_body = std::move((*query->contexts_)[index].io);
      }
      QUIXOTE_TRACE(task_trace::InvokeScope trace_invoke;)
      if (cpu_task) completion.result = (*query->contexts_)[index].invoke(*query, index);
      else io_body();
    } catch (...) {
      completion.error = std::current_exception();
    }
  }

  bool LaunchLocked(const std::shared_ptr<QueryState>& query, std::size_t index, bool cpu_task,
                    std::unique_lock<std::mutex>& lock) noexcept {
    auto& context = (*query->contexts_)[index];
    auto& inflight = cpu_task ? cpu_inflight : io_inflight;
    auto& executor = cpu_task ? cpu : io;
    ++query->pending_;
    ++inflight;
    if (cpu_task) {
      --query->cpu_ready_;
      ++query->cpu_running_;
      context.phase = ExecutionContext::Phase::Running;
      context.wake_pending = false;
      RefreshCpu(*query);
    } else {
      --query->io_ready_;
      context.io_pending = false;
      context.io_running = true;
    }
    try {
      QUIXOTE_TRACE(const auto trace_task = task_trace::NextID();
        task_trace::Record(task_trace::Kind::task_submit, query.get(), trace_task, (index << 1) | cpu_task);)
      std::function<void()> task = [query = query, index, cpu_task QUIXOTE_TRACE_CAPTURE(trace_task)]() mutable {
        Run(query, index, cpu_task QUIXOTE_TRACE_CAPTURE(trace_task));
        if (!cpu_task) {
          auto runtime = query->runtime_;
          query.reset();
          FinishIoCallback(runtime);
        }
      };
      if (cpu_task) {
        // Keep the registry/context alive even if the callback finishes before Submit returns.
        ++query->pending_;
        bool accepted = false;
        std::exception_ptr error;
        lock.unlock();
        try {
          accepted = executor->Submit(std::move(task));
          if (!accepted) throw EngineError(ErrorCode::Internal, "executor rejected a reserved task slot");
        } catch (...) { error = std::current_exception(); }
        task = {};
        lock.lock();
        if (error) {
          --query->pending_;
          --cpu_inflight;
          --query->cpu_running_;
          FailLocked(*query, error);
          // A later error can own foreign state even when cancellation won first.
          lock.unlock();
          error = {};
          lock.lock();
        }
        --query->pending_;
        return accepted;
      }
      const bool accepted = executor->Submit(std::move(task));
      if (accepted) {
        RefreshIo(*query);
        return true;
      }
      throw EngineError(ErrorCode::Internal, "executor rejected a reserved task slot");
    } catch (...) {
      --query->pending_;
      --inflight;
      if (cpu_task) --query->cpu_running_;
      else {
        const bool before = CpuReady(context);
        context.io_running = false;
        UpdateReadyCount(*query, before, CpuReady(context));
      }
      FailLocked(*query, std::current_exception());
    }
    return false;
  }

  static void WakeContext(ExecutionContext& context) noexcept {
    if (context.phase == ExecutionContext::Phase::Running) context.wake_pending = true;
    else if (context.phase == ExecutionContext::Phase::Waiting) context.phase = ExecutionContext::Phase::Ready;
  }

  void WakeLocked(QueryState& query) noexcept {
    if (query.terminal_ || !query.contexts_) return;
    for (auto& context : *query.contexts_) {
      QUIXOTE_TRACE(const bool was_waiting = context.phase == ExecutionContext::Phase::Waiting;)
      const bool before = CpuReady(context);
      WakeContext(context);
      UpdateReadyCount(query, before, CpuReady(context));
      QUIXOTE_TRACE(if (was_waiting && context.phase == ExecutionContext::Phase::Ready && !context.io_pending && !context.io_running)
        task_trace::Record(task_trace::Kind::context_ready, &query, 0, ((&context - query.contexts_->data()) << 1) | 1);)
    }
    RefreshCpu(query);
  }

  static std::size_t NextCpuContext(const QueryState& query) noexcept {
    for (std::size_t offset = 0; offset < query.context_count_; ++offset) {
      const auto index = (query.next_context_ + offset) % query.context_count_;
      if (CpuReady((*query.contexts_)[index])) return index;
    }
    return query.context_count_;
  }

  bool ReserveReadContinuationLocked(QueryState& query, std::size_t index) noexcept {
    AdmitLocked();
    QUIXOTE_TRACE(
      const auto& observed = (*query.contexts_)[index];
      const auto* observed_next = cpu_unassigned.first ? cpu_unassigned.first : cpu_assigned.first;
      const uint64_t flags = uint64_t(query.terminal_) |
          (uint64_t(!CpuReady(observed)) << 1) |
          (uint64_t(cpu_inflight >= cpu->capacity()) << 2) |
          (uint64_t(io_ready.first != nullptr) << 3) |
          (uint64_t(observed_next != &query) << 4) |
          (uint64_t(NextCpuContext(query) != index) << 5) |
          (uint64_t(observed.phase == ExecutionContext::Phase::Running) << 6);
      task_trace::Record(task_trace::Kind::read_handoff, &query, 0, (index << 8) | flags);
    )
    if (query.terminal_ || !CpuReady((*query.contexts_)[index]) ||
        cpu_inflight >= cpu->capacity() || io_ready.first) return false;
    auto* next = cpu_unassigned.first ? cpu_unassigned.first : cpu_assigned.first;
    if (next != &query || NextCpuContext(query) != index) return false;
    RemoveCpu(query);
    auto& context = (*query.contexts_)[index];
    --query.cpu_ready_;
    ++query.cpu_running_;
    ++query.pending_;
    ++cpu_inflight;
    context.phase = ExecutionContext::Phase::Running;
    context.wake_pending = false;
    query.next_context_ = (index + 1) % query.context_count_;
    RefreshCpu(query);
    return true;
  }

  void Complete(const std::shared_ptr<QueryState>& query, std::size_t index, bool cpu_task,
                InvokeResult result, std::exception_ptr error) noexcept {
    bool resume = false;
    QUIXOTE_TRACE(task_trace::Mark(task_trace::Kind::complete_begin);)
    {
      std::lock_guard lock(mutex);
      QUIXOTE_TRACE(task_trace::Mark(task_trace::Kind::complete_locked);)
      auto& context = (*query->contexts_)[index];
      const bool before = CpuReady(context);
      --query->pending_;
      if (cpu_task) { --cpu_inflight; --query->cpu_running_; }
      else context.io_running = false;
      if (error) FailLocked(*query, std::move(error));
      if (cpu_task) {
        if (!query->terminal_) {
          switch (result) {
            case InvokeResult::Ready: context.phase = ExecutionContext::Phase::Ready; break;
            case InvokeResult::Waiting:
              context.phase = context.wake_pending ? ExecutionContext::Phase::Ready : ExecutionContext::Phase::Waiting;
              break;
            case InvokeResult::Finished:
              context.phase = ExecutionContext::Phase::Finished;
              if (++query->finished_contexts_ == query->context_count_) query->terminal_ = true;
              break;
            case InvokeResult::Cancelled: CancelLocked(*query); break;
          }
        }
      } else if (!query->terminal_) WakeContext(context);
      UpdateReadyCount(*query, before, CpuReady(context));
      RefreshCpu(*query);
      RefreshIo(*query);
      QUIXOTE_TRACE(if (query->phase_ == QueryState::Phase::Active && context.phase == ExecutionContext::Phase::Ready &&
                       !context.io_pending && !context.io_running)
        task_trace::Record(task_trace::Kind::context_ready, query.get(), 0, (index << 1) | 1);)
      if (!cpu_task && read_continuation) resume = ReserveReadContinuationLocked(*query, index);
    }
    QUIXOTE_TRACE(task_trace::Mark(task_trace::Kind::complete_unlocked);)
    if (resume) {
      try {
        QUIXOTE_TRACE(const auto trace_task = task_trace::NextID();
          task_trace::Record(task_trace::Kind::task_submit, query.get(), trace_task, (index << 1) | 1);)
        struct Borrowed {
          const std::shared_ptr<QueryState>& query;
          std::size_t index;
          QUIXOTE_TRACE(uint64_t trace_task;)
        } borrowed{query, index QUIXOTE_TRACE_CAPTURE(trace_task)};
        if (cpu->TryRunBorrowed([](void* state) noexcept {
              auto& next = *static_cast<Borrowed*>(state);
              Run(next.query, next.index, true QUIXOTE_TRACE_CAPTURE(next.trace_task));
            }, &borrowed)) {
          QUIXOTE_TRACE(task_trace::Record(task_trace::Kind::read_borrowed, query.get(), 0, index);)
          return;
        }
        QUIXOTE_TRACE(task_trace::Record(task_trace::Kind::read_fallback, query.get(), 0, index);)
        if (!cpu->Submit([query, index QUIXOTE_TRACE_CAPTURE(trace_task)] {
              Run(query, index, true QUIXOTE_TRACE_CAPTURE(trace_task));
            })) throw EngineError(ErrorCode::Internal, "executor rejected a reserved continuation slot");
      } catch (...) {
        QUIXOTE_TRACE(task_trace::Record(task_trace::Kind::read_handoff_error, query.get(), 0, index);)
        Complete(query, index, true, InvokeResult::Cancelled, std::current_exception());
        return;
      }
    }
    if (cpu_task) Pump();
  }

  static void FinishIoCallback(const std::shared_ptr<RuntimeState>& runtime) noexcept {
    runtime->Pump(true);
  }

  void MemoryChanged() noexcept override { Pump(); }

  bool LaunchIoLocked(std::unique_lock<std::mutex>& lock) noexcept {
    auto& query = *io_ready.first;
    RemoveIo(query);
    std::size_t index = 0;
    while (index < query.context_count_ && !(*query.contexts_)[index].io_pending) ++index;
    if (index == query.context_count_) {
      try { throw EngineError(ErrorCode::Internal, "runnable I/O query has no pending context"); }
      catch (...) { FailLocked(query, std::current_exception()); }
      return false;
    }
    return LaunchLocked(*query.registry_position_, index, false, lock);
  }

  void Pump(bool finish_io = false) noexcept {
    for (;;) {
      std::shared_ptr<QueryState> cleanup;
      bool call_hook = false;
      {
        std::unique_lock lock(mutex);
        AdmitLocked();
        for (;;) {
          bool launched = false;
          if (io_ready.first && io_inflight < io->capacity()) {
            LaunchIoLocked(lock);
            launched = true;
          }
          auto* ready = cpu_unassigned.first ? cpu_unassigned.first : cpu_assigned.first;
          if (ready && cpu_inflight < cpu->capacity()) {
            auto& query = *ready;
            RemoveCpu(query);
            const auto index = NextCpuContext(query);
            if (index == query.context_count_) {
              try { throw EngineError(ErrorCode::Internal, "runnable CPU query has no ready context"); }
              catch (...) { FailLocked(query, std::current_exception()); }
            } else {
              query.next_context_ = (index + 1) % query.context_count_;
              LaunchLocked(*query.registry_position_, index, true, lock);
            }
            launched = true;
          }
          if (!launched) break;
        }
        for (const auto& query : queries) {
          if (!query->terminal_ || query->phase_ == QueryState::Phase::Finalizing) continue;
          if (query->hook_needed_ && !query->hook_called_) {
            query->hook_called_ = true;
            query->hook_running_ = true;
            cleanup = query;
            call_hook = true;
            break;
          }
          if (query->pending_ == 0 && !query->hook_running_) {
            RemoveCpu(*query);
            RemoveIo(*query);
            query->phase_ = QueryState::Phase::Finalizing;
            cleanup = query;
            break;
          }
        }
        if (!cleanup && finish_io) {
          --io_inflight;
          if (io_ready.first && io_inflight < io->capacity() && !LaunchIoLocked(lock)) {
            ++io_inflight;
            continue;
          }
          // Retire only after cleanup; a replacement read must see no more callbacks.
          return;
        }
      }
      if (!cleanup) return;
      if (call_hook) {
        try { if (cleanup->cancel_hook_) cleanup->cancel_hook_(); }
        catch (...) {
          std::lock_guard lock(mutex);
          FailLocked(*cleanup, std::current_exception());
        }
        std::lock_guard lock(mutex);
        cleanup->hook_running_ = false;
      } else {
        // Captures may release foreign arrays or call host code; keep locks free.
        cleanup->contexts_.reset();
        cleanup->context_resource_.reset();
        cleanup->prepared_ = {};
        cleanup->cancel_hook_ = {};
        {
          std::lock_guard lock(mutex);
          if (cleanup->budget_) cleanup->budget_->Close();
          cleanup->budget_.reset();
          cleanup->phase_ = QueryState::Phase::Done;
          queries.erase(cleanup->registry_position_);
          changed.notify_all();
          QUIXOTE_TRACE(task_trace::Record(task_trace::Kind::query_done, cleanup.get());)
        }
      }
    }
  }

  void CancelSession(const std::shared_ptr<SessionState>& session, bool close) noexcept {
    {
      std::lock_guard lock(mutex);
      if (close) session->closed = true;
      for (const auto& query : queries) {
        if (query->session_ == session) CancelLocked(*query);
      }
    }
    Pump();
  }

  void CloseSession(const std::shared_ptr<SessionState>& session) {
    CheckExternal();
    CancelSession(session, true);
    std::unique_lock lock(mutex);
    changed.wait(lock, [&] {
      for (const auto& query : queries) if (query->session_ == session) return false;
      return true;
    });
  }

  void Close() {
    CheckExternal();
    {
      std::lock_guard lock(mutex);
      closed = true;
      for (const auto& query : queries) CancelLocked(*query);
    }
    Pump();
    {
      std::unique_lock lock(mutex);
      changed.wait(lock, [&] { return queries.empty(); });
    }
    cpu->Close();
    io->Close();
  }

  RuntimeOptions options;
  std::shared_ptr<MemoryLedger> ledger;
  std::unique_ptr<Executor> cpu, io;
  MetadataCharge metadata;
  mutable std::mutex mutex;
  std::condition_variable changed;
  std::list<std::shared_ptr<QueryState>> queries;
  ReadyQueue cpu_unassigned, cpu_assigned, io_ready;
  // I/O slots cover the whole runtime callback, including borrowed CPU work.
  std::size_t cpu_inflight = 0, io_inflight = 0;
  const bool read_continuation = [] {
    const auto* value = std::getenv("QUIXOTE_RESEARCH_IO_INLINE");
    return !value || value[0] == '1';
  }();
  bool closed = false;
};

QueryState::QueryState(std::shared_ptr<RuntimeState> runtime, std::shared_ptr<SessionState> session,
    uint64_t limit, Invocation invoke, std::function<void()> cancel_hook, std::size_t contexts)
    : runtime_(std::move(runtime)), session_(std::move(session)), limit_(limit),
      metadata_(runtime_->ledger, sizeof(QueryState)), prepared_(std::move(invoke)),
      cancel_hook_(std::move(cancel_hook)), context_count_(contexts) {
  QUIXOTE_TRACE(task_trace::Record(task_trace::Kind::query_create, this, task_trace::CallerID());)
}

std::shared_ptr<QueryBudget> QueryState::budget() const {
  std::lock_guard lock(runtime_->mutex);
  if (!budget_) throw EngineError(ErrorCode::Invalid, "query has no active budget");
  return budget_;
}

void QueryState::RestrictWorkingMemory(uint64_t additional_bytes) {
  if (additional_bytes >= limit_) return;
  bool changed = false;
  {
    std::lock_guard lock(runtime_->mutex);
    if (!terminal_ && budget_) changed = budget_->RestrictRemaining(additional_bytes);
  }
  if (changed) runtime_->Pump();
}

bool QueryState::ShouldYield() const {
  std::lock_guard lock(runtime_->mutex);
  const auto other = [this](const RuntimeState::ReadyQueue& queue) {
    return queue.first && (queue.first != this || queue.first->cpu_link_.next);
  };
  return other(runtime_->cpu_unassigned) || other(runtime_->cpu_assigned);
}

void QueryState::Wake() noexcept {
  {
    std::lock_guard lock(runtime_->mutex);
    runtime_->WakeLocked(*this);
  }
  runtime_->Pump();
}

void QueryState::StartIO(std::size_t index, std::function<void()> body) {
  {
    std::lock_guard lock(runtime_->mutex);
    if (terminal_) return;
    if (!contexts_ || index >= contexts_->size()) throw EngineError(ErrorCode::Invalid, "invalid context");
    auto& context = (*contexts_)[index];
    if (!body || context.phase != ExecutionContext::Phase::Running || context.io_pending || context.io_running) {
      throw EngineError(ErrorCode::Invalid, "query cannot start another I/O operation");
    }
    context.io = std::move(body);
    context.io_pending = true;
    ++io_ready_;
    runtime_->RefreshIo(*this);
    QUIXOTE_TRACE(task_trace::Record(task_trace::Kind::context_ready, this, 0, index << 1);)
  }
  runtime_->Pump();
}

void QueryState::Cancel() noexcept {
  {
    std::lock_guard lock(runtime_->mutex);
    runtime_->CancelLocked(*this);
  }
  runtime_->Pump();
}

void QueryState::Fail(std::exception_ptr error) noexcept {
  {
    std::lock_guard lock(runtime_->mutex);
    if (error) runtime_->FailLocked(*this, std::move(error));
  }
  runtime_->Pump();
}

void QueryState::FinishOutput() noexcept {
  {
    std::lock_guard lock(runtime_->mutex);
    if (phase_ == Phase::Active) runtime_->StopLocked(*this);
  }
  runtime_->Pump();
}

bool QueryState::WaitFor(std::chrono::milliseconds duration) const {
  runtime_->CheckExternal();
  std::unique_lock lock(runtime_->mutex);
  return runtime_->changed.wait_for(lock, duration, [&] { return phase_ == Phase::Done; });
}

void QueryState::Wait() const {
  runtime_->CheckExternal();
  QUIXOTE_TRACE(task_trace::Record(task_trace::Kind::wait_begin, this);)
  std::exception_ptr error;
  {
    std::unique_lock lock(runtime_->mutex);
    runtime_->changed.wait(lock, [&] { return phase_ == Phase::Done; });
    QUIXOTE_TRACE(task_trace::Record(task_trace::Kind::wait_ready, this);)
    error = error_;
  }
  QUIXOTE_TRACE(task_trace::Record(task_trace::Kind::wait_return, this);)
  if (error) std::rethrow_exception(error);
}

void QueryState::Export(const Buffer& buffer) {
  {
    std::lock_guard lock(runtime_->mutex);
    buffer.Export();
  }
  runtime_->Pump();
}

void QueryState::Export(const Batch& batch) {
  TransferOutput(batch);
  runtime_->Pump();
}

void QueryState::TransferOutput(const Batch& batch) {
  std::lock_guard lock(runtime_->mutex);
  if (error_) std::rethrow_exception(error_);
  ExportBatch(batch);
}

void QueryState::TransferOutput(const Table& table) {
  QUIXOTE_TRACE(task_trace::Record(task_trace::Kind::output_export_begin, this);)
  std::lock_guard lock(runtime_->mutex);
  QUIXOTE_TRACE(task_trace::Record(task_trace::Kind::output_export_locked, this);)
  if (error_) std::rethrow_exception(error_);
  ExportTableBuffers(table);
  QUIXOTE_TRACE(task_trace::Record(task_trace::Kind::output_export_end, this);)
}

std::size_t RuntimeAccess::CpuCapacity(const SessionBinding& binding) {
  return binding.runtime->state_->options.cpu_threads;
}

std::shared_ptr<MemoryLedger> RuntimeAccess::Ledger(const SessionBinding& binding) {
  return binding.runtime->state_->ledger;
}

SessionBinding RuntimeAccess::Bind(const Session& session) {
  return {session.runtime_, session.state_};
}

std::shared_ptr<QueryState> RuntimeAccess::Start(Session& session, Invocation invoke,
    std::optional<uint64_t> memory_limit, std::function<void()> cancel_hook, std::size_t contexts) {
  return Start(Bind(session), std::move(invoke), memory_limit, std::move(cancel_hook), contexts);
}

std::shared_ptr<QueryState> RuntimeAccess::Start(const SessionBinding& binding, Invocation invoke,
    std::optional<uint64_t> memory_limit, std::function<void()> cancel_hook, std::size_t contexts) {
  const auto limit = memory_limit.value_or(binding.session->limit);
  if (!invoke || limit == 0 || contexts == 0) throw EngineError(ErrorCode::Invalid, "query requires a body and positive budget");
  auto runtime = binding.runtime->state_;
  auto query = std::make_shared<QueryState>(runtime, binding.session, limit,
                                           std::move(invoke), std::move(cancel_hook), contexts);
  {
    std::lock_guard lock(runtime->mutex);
    if (runtime->closed || binding.session->closed) {
      throw EngineError(ErrorCode::Invalid, "runtime or session is closed");
    }
    runtime->RegisterLocked(query);
    QUIXOTE_TRACE(task_trace::Record(task_trace::Kind::query_queue, query.get());)
  }
  runtime->Pump();
  return query;
}
}  // namespace quixote::detail

namespace quixote {
Runtime::Runtime(std::shared_ptr<detail::RuntimeState> state) : state_(std::move(state)) {}
Runtime::~Runtime() { Close(); }
std::shared_ptr<Runtime> detail::RuntimeAccess::Make(RuntimeOptions options,
    std::unique_ptr<Executor> (*make_cpu)(std::size_t)) {
  if (options.cpu_threads == 0 || options.io_threads == 0 || options.memory_limit == 0) {
    throw EngineError(ErrorCode::Invalid, "runtime capacities must be positive");
  }
  auto state = std::make_shared<RuntimeState>(options, make_cpu(options.cpu_threads));
  state->ledger->observer = state;
  return std::shared_ptr<Runtime>(new Runtime(std::move(state)));
}
std::shared_ptr<Runtime> Runtime::Make(RuntimeOptions options) {
  return detail::RuntimeAccess::Make(options, detail::MakeThreadPool);
}
void Runtime::Close() { state_->Close(); }
MemoryStats Runtime::stats() const { return state_->ledger->stats(); }

Session::Session(std::shared_ptr<Runtime> runtime, uint64_t query_memory_limit)
    : runtime_(std::move(runtime)) {
  if (!runtime_ || query_memory_limit == 0) {
    throw EngineError(ErrorCode::Invalid, "session needs a runtime and positive query budget");
  }
  auto state = std::make_shared<detail::SessionState>(runtime_->state_->ledger, query_memory_limit);
  std::lock_guard lock(runtime_->state_->mutex);
  if (runtime_->state_->closed) throw EngineError(ErrorCode::Invalid, "runtime is closed");
  state_ = std::move(state);
}
Session::~Session() { Close(); }
void Session::Cancel() noexcept { runtime_->state_->CancelSession(state_, false); }
void Session::Close() { runtime_->state_->CloseSession(state_); }
}  // namespace quixote
