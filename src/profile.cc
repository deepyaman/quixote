// SPDX-License-Identifier: Apache-2.0
#include "profile.h"
#include "native_thread_id.h"
#include <algorithm>
#include <chrono>
#include <ctime>
#include <iomanip>
#include <random>
#include <sstream>

namespace quixote::detail {
namespace {
uint64_t Wall() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count();
}
}  // namespace
uint64_t QueryProfiler::ThreadCpu() {
  timespec value{};
  clock_gettime(CLOCK_THREAD_CPUTIME_ID, &value);
  return uint64_t(value.tv_sec) * 1000000000 + value.tv_nsec;
}
void ProfileMaximum(uint64_t& value, uint64_t sample) {
  std::atomic_ref ref(value);
  auto current = ref.load(std::memory_order_relaxed);
  while (current < sample && !ref.compare_exchange_weak(current, sample, std::memory_order_relaxed)) {}
}
QueryProfiler::QueryProfiler(size_t cpu_threads, size_t io_threads)
    : origin(Wall()), events_(std::make_unique_for_overwrite<Event[]>(capacity)) {
  result_.start_unix_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count();
  result_.cpu_threads = cpu_threads;
  result_.io_threads = io_threads;
  std::random_device random;
  std::ostringstream id;
  id << std::hex << std::setfill('0');
  for (int i = 0; i < 4; ++i) id << std::setw(8) << uint32_t(random());
  result_.trace_id = id.str();
}
ProfileSlot* QueryProfiler::Operator(std::string name, std::string detail) {
  const auto id = static_cast<uint32_t>(slots_.size());
  return &slots_.emplace_back(*this, OperatorProfile{.id=id, .name=std::move(name),
                               .detail=std::move(detail), .start_ns=UINT64_MAX});
}
void ProfileScope::Start(const char* name, ProfilePhase phase) {
  child_wall_ = child_cpu_ = 0;
  name_ = name;
  phase_ = phase;
  previous_ = current_;
  current_ = this;
  start_ = Wall() - slot_->owner.origin;
  cpu_ = QueryProfiler::ThreadCpu();
}
void ProfileScope::End() {
  auto cpu = QueryProfiler::ThreadCpu() - cpu_;
  auto end = Wall() - slot_->owner.origin;
  auto elapsed = end - start_;
  current_ = previous_;
  auto& op = slot_->op;
  if (previous_ && previous_->slot_ == slot_) {
    // The enclosing interval charges this operator. Only time spent in a
    // different operator below this scope needs to be excluded from it.
    previous_->child_wall_ += child_wall_;
    previous_->child_cpu_ += child_cpu_;
  } else {
    if (previous_) {
      previous_->child_wall_ += elapsed;
      previous_->child_cpu_ += cpu;
    }
    ProfileSlot::Add(op.wall_ns, elapsed - child_wall_);
    ProfileSlot::Add(op.cpu_ns, cpu - child_cpu_);
    std::atomic_ref first(op.start_ns);
    auto observed = first.load(std::memory_order_relaxed);
    while (start_ < observed &&
           !first.compare_exchange_weak(observed, start_, std::memory_order_relaxed)) {}
    ProfileMaximum(op.end_ns, end);
  }
  switch (phase_) {
    case ProfilePhase::Build: ProfileSlot::Add(op.build_ns, elapsed); break;
    case ProfilePhase::Probe: ProfileSlot::Add(op.probe_ns, elapsed); break;
    case ProfilePhase::Spill: ProfileSlot::Add(op.spill_ns, elapsed); break;
    case ProfilePhase::Read: ProfileSlot::Add(op.io_reads, 1); [[fallthrough]];
    case ProfilePhase::Write:
      ProfileSlot::Add(op.io_ns, elapsed);
      ProfileSlot::Add(op.io_bytes, bytes);
      break;
    case ProfilePhase::Work: break;
  }
  if (name_) slot_->owner.Span(name_, op.id, start_, end, cpu, rows, bytes);
}
void QueryProfiler::Span(const char* name, uint32_t op, uint64_t start, uint64_t end,
                         uint64_t cpu, uint64_t rows, uint64_t bytes) {
  auto index = next_.fetch_add(1, std::memory_order_relaxed);
  if (index < capacity)
    events_[index] = {name, op, uint32_t(NativeThreadID()), start, end, cpu, rows, bytes};
}
uint64_t QueryProfiler::Now() const { return Wall() - origin; }
QueryProfile QueryProfiler::Finish() {
  result_.total_wall_ns = Wall() - origin;
  result_.total_cpu_ns = task_cpu.load(std::memory_order_relaxed);
  result_.peak_working_bytes = peak_working;
  result_.peak_reserved_bytes = peak_reserved;
  result_.peak_spilled_bytes = peak_spill;
  for (auto& slot : slots_) {
    if (slot.op.start_ns == UINT64_MAX) slot.op.start_ns = 0;
    result_.total_spilled_bytes += slot.op.spill_bytes_written;
    result_.operators.push_back(std::move(slot.op));
  }
  const auto n = std::min<uint64_t>(capacity, next_.load());
  result_.spans_dropped = next_.load() - n;
  result_.spans.reserve(n + 1);
  result_.spans.push_back({1, 0, 0, uint32_t(NativeThreadID()), "Query", 0, result_.total_wall_ns, result_.total_cpu_ns});
  for (size_t i = 0; i < n; ++i) {
    const auto& e = events_[i];
    result_.spans.push_back({2 + slots_.size() + i, 2ULL + e.op, e.op, e.tid, e.name, e.start, e.end, e.cpu, e.rows, e.bytes});
  }
  events_.reset();
  return std::move(result_);
}
}  // namespace quixote::detail
