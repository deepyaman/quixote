// SPDX-License-Identifier: Apache-2.0
#pragma once

// Benchmark instrumentation has no code or private-layout cost in normal builds.
#ifdef QUIXOTE_TASK_TRACE
#define QUIXOTE_TRACE(...) __VA_ARGS__
#define QUIXOTE_TRACE_CAPTURE(name) , name

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace quixote::detail::task_trace {
enum class Kind {
  caller_begin, caller_end, query_create, query_queue, query_admit, query_done,
  context_ready, task_submit, worker_begin, runtime_begin, entry_locked, entry_ready,
  invoke_begin, invoke_end, complete_begin, complete_locked, complete_unlocked,
  runtime_end, body_end, captures_released, worker_end, wait_begin, wait_ready, wait_return,
  output_publish, output_wait_begin, output_wait_ready, output_handoff,
  caller_cpu, worker_cpu, initialization_begin, initialization_owner,
  initialization_built, initialization_cpu, initialization_end,
  output_export_begin, output_export_locked, output_export_end,
  read_handoff, read_borrowed, read_fallback, read_handoff_error,
  initialization_constructed, zstd_begin, zstd_end
};
uint64_t Now() noexcept;
uint64_t NextID() noexcept;
uint64_t CallerID() noexcept;
void RegisterThread() noexcept;
void Record(Kind kind, const void* object, uint64_t task = 0, uint64_t value = 0) noexcept;

// One collector per diagnostic process. Construct before creating executors;
// close every runtime and join callers before Save, then keep it alive until
// all executors have been destroyed. Empty directory disables collection.
class Recorder {
 public:
  explicit Recorder(std::string directory, std::size_t capacity = 2 * 1024 * 1024);
  ~Recorder();
  void Start() noexcept;
  std::string Save();
  bool enabled() const noexcept { return impl_ != nullptr; }
 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
  friend void Record(Kind, const void*, uint64_t, uint64_t) noexcept;
  friend class WorkerScope;
  friend class CallerScope;
  friend class InitializationScope;
};

class CallerScope {
 public:
  explicit CallerScope(bool short_query, uint64_t index = 0) noexcept;
  ~CallerScope();
 private:
  uint64_t id_, previous_, short_;
  Recorder* recorder_ = nullptr;
  uint64_t cpu_begin_ = 0;
};

// Lives outside the actual executor callback, through capture release and
// executor settlement. Its destructor must never access the executor itself.
class WorkerScope {
 public:
  WorkerScope() noexcept;
  ~WorkerScope();
  void Attach(const void* query, uint64_t task, uint64_t value) noexcept;
  void FinishHandoff() noexcept;
  void Mark(Kind kind) const noexcept;
  void MarkQuery(Kind kind) const noexcept;
  void InitializationEnd(uint64_t cpu_ns) const noexcept;
 private:
  WorkerScope* previous_ = nullptr;
  Recorder* recorder_ = nullptr;
  const void* query_ = nullptr;
  uint64_t task_ = 0, value_ = 0, begin_ = 0, cpu_begin_ = 0;
};
void Mark(Kind kind) noexcept;
void MarkQuery(Kind kind) noexcept;
void FinishHandoff() noexcept;
class RuntimeScope {
 public:
  RuntimeScope(const void* query, uint64_t task, uint64_t value) noexcept;
  ~RuntimeScope();
};
class InvokeScope {
 public:
  InvokeScope() noexcept { Mark(Kind::invoke_begin); }
  ~InvokeScope() { Mark(Kind::invoke_end); }
};
class ZstdScope {
 public:
  ZstdScope() noexcept { Mark(Kind::zstd_begin); }
  ~ZstdScope() { Mark(Kind::zstd_end); }
};
class InitializationScope {
 public:
  explicit InitializationScope(bool enabled) noexcept;
  ~InitializationScope();
 private:
  Recorder* recorder_ = nullptr;
  uint64_t cpu_begin_ = 0;
};
}  // namespace quixote::detail::task_trace
#else
#define QUIXOTE_TRACE(...)
#define QUIXOTE_TRACE_CAPTURE(name)
#endif
