// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <atomic>
#include <deque>
#include <memory>
#include "quixote/profile.h"

namespace quixote::detail {
class QueryProfiler;
struct ProfileSlot {
  QueryProfiler& owner;
  OperatorProfile op;
  void Parent(ProfileSlot* parent) {
    // A shared materialization appears once, under its first consumer.
    if (parent && !op.parent_id) op.parent_id = parent->op.id;
  }
  static void Add(uint64_t& target, uint64_t delta) noexcept {
    std::atomic_ref(target).fetch_add(delta, std::memory_order_relaxed);
  }
  void Input(uint64_t n) { Add(op.rows_in, n); Add(op.batches_in, 1); }
  void BuildInput(uint64_t n) { Input(n); Add(op.build_rows, n); }
  void ProbeInput(uint64_t n) { Input(n); Add(op.probe_rows, n); }
  void Output(uint64_t n) { Add(op.rows_out, n); Add(op.batches_out, 1); }
};
enum class ProfilePhase { Work, Build, Probe, Spill, Read, Write };
class ProfileScope {
 public:
  ProfileScope(ProfileSlot* slot, const char* name = nullptr, ProfilePhase phase = ProfilePhase::Work)
      : slot_(slot) { if (slot) Start(name, phase); }
  ~ProfileScope() { if (slot_) End(); }
  ProfileScope(const ProfileScope&) = delete;
  static ProfileSlot* Current() { return current_ ? current_->slot_ : nullptr; }
  uint64_t rows = 0, bytes = 0;
 private:
  void Start(const char* name, ProfilePhase phase);
  void End();
  static inline thread_local ProfileScope* current_ = nullptr;
  ProfileSlot* slot_;
  ProfileScope* previous_;
  const char* name_;
  ProfilePhase phase_;
  uint64_t start_, cpu_, child_wall_, child_cpu_;
};
class QueryProfiler {
 public:
  QueryProfiler(size_t cpu_threads, size_t io_threads);
  ProfileSlot* Operator(std::string name, std::string detail = {});
  uint64_t Now() const;
  static uint64_t ThreadCpu();
  std::atomic<uint64_t> task_cpu{0};
  QueryProfile Finish();
  void Span(const char* name, uint32_t op, uint64_t start, uint64_t end,
            uint64_t cpu, uint64_t rows, uint64_t bytes);
  const uint64_t origin;
  uint64_t peak_working = 0, peak_reserved = 0, peak_spill = 0, live_spill = 0;
 private:
  // Fixed POD storage. Pages are touched only as matching phase spans complete.
  struct Event {
    const char* name;
    uint32_t op, tid;
    uint64_t start, end, cpu, rows, bytes;
  };
  static constexpr size_t capacity = 65536;
  std::unique_ptr<Event[]> events_;
  std::atomic<uint64_t> next_{0};
  std::deque<ProfileSlot> slots_;
  QueryProfile result_;
};
void ProfileMaximum(uint64_t& value, uint64_t sample);
}  // namespace quixote::detail
