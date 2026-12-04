// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <utility>
#include <vector>
#include "expression.h"
#include "profile.h"
#include "kernels.h"
#include "runtime.h"
#include "scan.h"
#include "quixote/query.h"

namespace quixote::detail {
struct JoinPlan;
struct SetPlan;
struct SourceReplay;
struct OutputState;
struct SharedResult;
size_t SetCountBatchRows(const GroupState& groups, size_t begin, size_t count, uint64_t byte_target);
struct Input {
  explicit Input(Table value) : schema(value.schema()), table(std::move(value)) {}
  explicit Input(std::shared_ptr<BatchSource> value) : schema(value->schema()), source(std::move(value)) {}
  explicit Input(std::shared_ptr<ScanPlan> value) : schema(value->schema()), scan(std::move(value)) {}
  Input(Schema value, std::shared_ptr<OutputState> previous)
      : schema(std::move(value)), channel(std::move(previous)) {}
  Input(Schema value, std::shared_ptr<const JoinPlan> plan)
      : schema(std::move(value)), join(std::move(plan)) {}
  Input(Schema value, std::shared_ptr<SharedResult> replay)
      : schema(std::move(value)), shared(std::move(replay)) {}
  Input(Schema value, std::shared_ptr<const SetPlan> plan)
      : schema(std::move(value)), set_op(std::move(plan)) {}
  std::shared_ptr<SharedResult> shared;
  std::shared_ptr<const JoinPlan> join;
  bool ClaimSource() { return !source->used_.exchange(true); }
  Schema schema;
  std::optional<Table> table;
  std::shared_ptr<BatchSource> source;
  std::shared_ptr<ScanPlan> scan;
  std::shared_ptr<OutputState> channel;
  std::shared_ptr<const SetPlan> set_op;
  std::shared_ptr<SourceReplay> source_replay;
  size_t replay_reader = 0;
};
struct OutputState {
  QueryProfiler* profiler = nullptr;
  ProfileSlot* op = nullptr;
  ProfileSlot* scan_op = nullptr;
  ProfileSlot* filter_op = nullptr;
  void CountOutput(uint64_t rows) { if (op) op->Output(rows); }
  void Fail() noexcept;
  void Notify() noexcept {
    if (internal_sink) has_batch.store(batch.has_value(), std::memory_order_release);
    sink_wake = true;
    if (!internal_sink) changed.notify_all();
  }
  // The channel mutex protects batch and extra. Only consumers using TakeBatch
  // enable max_buffered > 1, and all buffered batches retain their working charge.
  size_t Count() const noexcept { return size_t(batch.has_value()) + extra_count; }
  bool Full() const noexcept {
    if (!batch) return false;
    return Count() >= max_buffered || (max_buffered_rows && buffered_rows >= max_buffered_rows);
  }
  InvokeResult BlockProducer() noexcept {
    producer_blocked = true;
    return InvokeResult::OutputBlocked;
  }
  void PushBatch(Batch value) {
    buffered_rows += value.num_rows();
    if (!batch) {
      batch.emplace(std::move(value));
      return;
    }
    if (extra.empty()) extra.resize(max_buffered > 1 ? max_buffered - 1 : 1);
    const auto slot = (extra_head + extra_count) % extra.size();
    extra[slot].emplace(std::move(value));
    ++extra_count;
  }
  std::optional<Batch> TakeBatch(bool* wake_producer = nullptr) {
    std::optional<Batch> first;
    first.swap(batch);
    if (first) buffered_rows = buffered_rows > first->num_rows() ? buffered_rows - first->num_rows() : 0;
    if (extra_count) {
      batch.swap(extra[extra_head]);
      extra_head = (extra_head + 1) % extra.size();
      --extra_count;
    }
    has_batch.store(batch.has_value(), std::memory_order_release);
    if (wake_producer && first) *wake_producer |= std::exchange(producer_blocked, false);
    return first;
  }
  std::mutex mutex;
  std::condition_variable changed;
  std::optional<Batch> batch;
  std::vector<std::optional<Batch>> extra;
  size_t extra_head = 0, extra_count = 0;
  std::atomic<bool> has_batch{false};
  size_t max_buffered = 1;
  uint64_t max_buffered_rows = 0, buffered_rows = 0;
  bool ordered_output = true, producer_blocked = false;
  size_t consumer = SIZE_MAX;
  std::optional<Table> table;
  // Fixed before execution; private sink storage is never handed to a caller.
  bool internal_sink = false;
  // Internal set counts materialize one group per distinct input row.
  bool set_counts = false;
  // Set during planning, before any task can release a private output slot.
  uint64_t retained_rows = 0;
  std::optional<SinkProducerBound> producer_bound;
  std::atomic<bool> finished{false}, failed{false};
  std::atomic<bool> source_claimed{false};
  std::atomic<bool> sink_wake{false};
  std::atomic<bool> stopped{false}, limit_reached{false};
};

// Per execution. The output mutex guards publication and the number of
// readers that have yet to acquire their own reference to the sealed table.
struct SharedResult {
  std::shared_ptr<OutputState> output = std::make_shared<OutputState>();
  std::atomic<bool> requested{false};
  size_t readers = 0;
};
Batch OwnSharedBuffers(const std::shared_ptr<QueryBudget>&, BudgetResource*, Batch, bool copy_all = false);
struct SharedProducer {
  std::shared_ptr<Input> input;
  std::shared_ptr<const BoundPlan> plan;
  std::shared_ptr<SharedResult> result;
};

// Holds finished batches until the batches before them have been published.
// Each context owns `depth` slots, so a later row group cannot take the slot
// of the context producing the next ordinal. A context uses its extra slots to
// run ahead while it waits for its turn, as long as few rows are waiting. The
// pipeline mutex protects all operations.
class OrderedBatches {
 public:
  OrderedBatches(std::size_t contexts, std::size_t depth, std::pmr::memory_resource* resource, bool ordered = true)
      : slots_(contexts * depth, resource), order_(resource), contexts_(contexts), ordered_(ordered) {
    // One slot per context is quick to search and must fit the smallest
    // budgets. A deeper buffer keeps an index of its slots.
    if (depth > 1) order_.reserve(slots_.size());
  }
  static uint64_t StorageBytes(std::size_t capacity, uint64_t cap) {
    WorkingBound total(cap);
    total.Add(capacity, sizeof(Slot));
    return total.bytes();
  }
  bool available(std::size_t slot) const { return !slots_[slot].reserved; }
  // A slot `context` may fill next, or SIZE_MAX. Its first slot is always
  // eligible. Another one is while fewer than `ahead_rows` rows are waiting.
  std::size_t FreeSlot(std::size_t context, uint64_t ahead_rows) const {
    if (!slots_[context].reserved) return context;
    if (waiting_rows_ >= ahead_rows) return SIZE_MAX;
    for (auto slot = context + contexts_; slot < slots_.size(); slot += contexts_)
      if (!slots_[slot].reserved) return slot;
    return SIZE_MAX;
  }
  void Reserve(std::size_t slot, uint64_t ordinal, uint64_t extent) {
    slots_[slot].reserved = true;
    slots_[slot].ordinal = ordinal;
    slots_[slot].extent = extent;
    ++count_;
    if (indexed() && ordered_) {
      order_.push_back({ordinal, slot});
      std::push_heap(order_.begin(), order_.end(), Later);
    }
  }
  void Publish(std::size_t slot, std::optional<Batch> batch) {
    if (batch) waiting_rows_ += batch->num_rows();
    slots_[slot].batch = std::move(batch);
    slots_[slot].ready = true;
    if (indexed() && !ordered_) order_.push_back({0, slot});
  }
  bool front_ready() const { return Front() != SIZE_MAX; }
  bool empty() const { return count_ == 0; }
  bool full(std::size_t additional = 0) const { return count_ + additional >= slots_.size(); }
  std::optional<Batch> Take() {
    const auto front = Front();
    if (front == SIZE_MAX) return {};
    if (indexed()) {
      if (ordered_) std::pop_heap(order_.begin(), order_.end(), Later);
      order_.pop_back();
    }
    auto& slot = slots_[front];
    auto batch = std::move(slot.batch);
    if (batch) waiting_rows_ -= batch->num_rows();
    next_ += slot.extent;
    slot = {};
    --count_;
    return batch;
  }
 private:
  struct Slot {
    std::optional<Batch> batch;
    uint64_t ordinal = 0, extent = 0;
    bool reserved = false, ready = false;
  };
  // Ordered: a heap of reserved slots, earliest ordinal first. Unordered: the ready slots.
  struct Entry { uint64_t ordinal; std::size_t slot; };
  static bool Later(const Entry& a, const Entry& b) { return a.ordinal > b.ordinal; }
  bool indexed() const { return slots_.size() > contexts_; }
  // The slot to publish next, or SIZE_MAX.
  std::size_t Front() const {
    if (!indexed()) {
      for (std::size_t i = 0; i < slots_.size(); ++i)
        if (slots_[i].ready && (!ordered_ || slots_[i].ordinal == next_)) return i;
      return SIZE_MAX;
    }
    if (order_.empty()) return SIZE_MAX;
    const auto& front = ordered_ ? order_.front() : order_.back();
    return !ordered_ || (front.ordinal == next_ && slots_[front.slot].ready) ? front.slot : SIZE_MAX;
  }
  std::pmr::vector<Slot> slots_;
  std::pmr::vector<Entry> order_;
  std::size_t contexts_;
  bool ordered_;
  std::size_t count_ = 0;
  uint64_t next_ = 0, waiting_rows_ = 0;
};

struct PreparedPipeline {
  Invocation invoke;
  uint64_t reservation;
  // Admit only context zero until shared initialization wakes its peers.
  bool serial_start = false;
  std::function<void()> cancel_sources;
};
PreparedPipeline MakePipeline(std::shared_ptr<Input> input, std::shared_ptr<const BoundPlan> plan,
    std::shared_ptr<OutputState> output, bool collect, std::size_t contexts, uint64_t limit,
    std::span<const SharedProducer> producers = {});
Invocation MakeSortPipeline(std::shared_ptr<Input> input, std::shared_ptr<const BoundPlan> plan,
    std::shared_ptr<OutputState> output, bool collect);
}  // namespace quixote::detail
