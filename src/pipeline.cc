// SPDX-License-Identifier: Apache-2.0
#include "join.h"
#include "runtime_filter.h"
#include "sort.h"
#include "kernels_ext.h"
#include "task_trace.h"
#include "grouping.h"
#include "filtered_collect.h"
#include "masked_reduce.h"
#include "decimal_reduce.h"
#include <algorithm>
#include "batch.h"
#include "quixote/error.h"

namespace quixote::detail {
void OutputState::Fail() noexcept {
  std::optional<Batch> discard_batch;
  std::optional<Table> discard_table;
  {
    std::lock_guard lock(mutex);
    failed = true;
    discard_batch.swap(batch);
    discard_table.swap(table);
    Notify();
  }
}

namespace {
uint64_t ScratchSlots(const BoundExpr& expr, uint64_t cap) {
  if (expr.op == Op::Literal || expr.op == Op::Column || !cap) return 0;
  WorkingBound count(cap);
  count.Add(1);
  if (expr.left) count.Add(ScratchSlots(*expr.left, cap - count.bytes()));
  if (expr.right) count.Add(ScratchSlots(*expr.right, cap - count.bytes()));
  if (expr.otherwise) count.Add(ScratchSlots(*expr.otherwise, cap - count.bytes()));
  return count.bytes();
}

uint64_t ReductionWorkingBytes(const BoundPlan& plan, uint64_t scan_bytes,
                              std::size_t contexts, uint64_t limit) {
  // The winning string and its output buffer can each span the query budget.
  for (const auto& value : plan.values)
    if (value->type == Type::Utf8) return limit;
  WorkingBound total(limit);
  total.Add(scan_bytes);
  if (total.bytes() == limit) return limit;
  constexpr uint64_t rows = 32768;
  // A reused slot can retain integer and decimal payloads; include growth overlap.
  constexpr uint64_t slot_bytes = 3 * (sizeof(KernelScratch::Slot) +
      rows * (sizeof(int64_t) + sizeof(Int128) + sizeof(std::string_view)) + 2 * ((rows + 7) / 8));
  const auto slot_cap = limit / slot_bytes + 1;
  uint64_t slots = 0;
  for (const auto& predicate : plan.predicates)
    slots = std::max(slots, ScratchSlots(*predicate, slot_cap));
  for (const auto& value : plan.values)
    if (value->op != Op::CountRows)
      slots = std::max(slots, ScratchSlots(*value->left, slot_cap));
  const auto has_decimals = std::any_of(plan.values.begin(), plan.values.end(),
      [](const auto& value) { return WideAggregate(*value); });
  WorkingBound per_context(limit);
  per_context.Add(slots, slot_bytes);
  if (!plan.predicates.empty()) per_context.Add(rows, 3 * sizeof(uint32_t));
  per_context.Add(plan.values.size(), 3 * sizeof(Accumulator));
  if (has_decimals) per_context.Add(plan.values.size(), 3 * sizeof(DecimalSum));
  total.Add(contexts, per_context.bytes());
  // Final merge, temporary/final descriptors, scalar payloads and table.
  total.Add(plan.values.size(), 3 * sizeof(Accumulator) +
      6 * sizeof(Column) + sizeof(Int128) + 1);
  if (has_decimals) total.Add(plan.values.size(), 3 * sizeof(DecimalSum));
  total.Add(3, sizeof(Batch));
  return total.bytes();
}

// A context owns its interned strings until it is merged or published. Charge
// small allocations in chunks so workers don't lock the budget for every key.
struct GroupContext {
  std::optional<std::pmr::unsynchronized_pool_resource> pool;
  std::optional<GroupState> state;

  void Init(std::pmr::memory_resource* resource, const BoundPlan& plan) {
    if (std::ranges::any_of(plan.keys, [](const auto& key) { return key->type == Type::Utf8; }))
      resource = &pool.emplace(std::pmr::pool_options{256, 128}, resource);
    state.emplace(resource, plan);
  }
  void Reset() {
    state.reset();
    pool.reset();
  }
};

// After input settles each context distributes its dense group IDs. A single
// context then owns each destination table. Both phases yield every 32K IDs.
struct ParallelGroupMerge {
  struct Source {
    Source(std::pmr::memory_resource* resource, size_t partitions)
        : buckets(partitions, resource) {}
    GroupState::Buckets buckets;
    size_t offset = 0;
    bool done = false;
  };
  struct Cursor { size_t source = 0, offset = 0; };
  ParallelGroupMerge(std::pmr::memory_resource* resource, const BoundPlan& plan,
                     size_t inputs, size_t partitions)
      : sources(resource), targets(partitions, resource), cursors(partitions, resource) {
    sources.reserve(inputs);
    for (size_t i = 0; i < inputs; ++i) sources.emplace_back(resource, partitions);
    for (auto& target : targets) target.Init(resource, plan);
  }

  void Merge(size_t partition, const std::pmr::vector<GroupContext>& groups) {
    auto& cursor = cursors[partition];
    auto& target = *targets[partition].state;
    size_t remaining = 32768;
    while (remaining && cursor.source < groups.size()) {
      const auto& rows = sources[cursor.source].buckets[partition];
      const auto count = std::min(remaining, rows.size() - cursor.offset);
      target.Merge(*groups[cursor.source].state, 0, count,
                   std::span(rows).subspan(cursor.offset, count));
      remaining -= count;
      cursor.offset += count;
      if (cursor.offset == rows.size()) {
        cursor.offset = 0;
        ++cursor.source;
      }
    }
    if (cursor.source == groups.size()) target.DropLookup();
  }
  std::pmr::vector<Source> sources;
  std::pmr::vector<GroupContext> targets;
  std::pmr::vector<Cursor> cursors;
  size_t sources_done = 0, targets_done = 0;
};

class Pipeline : public std::enable_shared_from_this<Pipeline> {
 public:
  // The rebound allocate_shared object must fit this checked envelope.
  static constexpr std::size_t AllocationBytes() { return 2 * sizeof(Pipeline); }
  static uint64_t InitialWorkingBytes(const Input& input, const BoundPlan& plan,
      const ScanProjection& projection, std::size_t contexts, uint64_t limit) {
    if (!input.scan || !plan.aggregate || !plan.keys.empty()) return limit;
    WorkingBound total(limit);
    total.Add(detail::ReductionWorkingBytes(plan,
        input.scan->ReductionWorkingBytes(projection, contexts, limit), contexts, limit));
    total.Add(AllocationBytes());
    total.Add(contexts, sizeof(ExecutionContext) + sizeof(Local));
    total.Add(OrderedBatches::StorageBytes(contexts, limit));
    return total.bytes();
  }

  Pipeline(std::shared_ptr<BudgetResource> resource, std::shared_ptr<QueryBudget> budget,
      std::shared_ptr<Input> input, std::shared_ptr<const BoundPlan> plan,
      std::shared_ptr<OutputState> output, bool collect, std::size_t contexts,
      ScanProjection& projection, const JoinFilters* filters)
      : resource_(std::move(resource)), budget_(std::move(budget)), input_(std::move(input)),
        plan_(std::move(plan)), output_(std::move(output)), collect_(collect),
        locals_(resource_.get()), groups_(plan_->keys.empty() ? 0 : contexts, resource_.get()),
        runtime_filters_(resource_.get()), ordered_(contexts, resource_.get()),
        collected_resource_(std::make_shared<BudgetResource>(budget_)),
        collected_(collected_resource_.get()) {
    locals_.reserve(contexts);
    has_decimal_sums_ = plan_->aggregate && std::any_of(plan_->values.begin(), plan_->values.end(),
        [](const auto& value) { return WideAggregate(*value); });
    for (std::size_t i = 0; i < contexts; ++i) locals_.emplace_back(resource_.get());
    for (auto& group : groups_) group.Init(resource_.get(), *plan_);
    if (filters) for (const auto& binding : *filters) {
      const auto& filter = *binding.filter;
      if (filter.empty()) { eof_ = true; break; }
      if (!input_->scan->NeedsRuntimeFilter(binding.source_column, filter)) continue;
      projection.filtering = true;
      auto pos = std::ranges::find(projection.filters, binding.source_column);
      runtime_filters_.push_back({size_t(pos - projection.filters.begin()), &filter});
      if (pos == projection.filters.end()) projection.filters.push_back(binding.source_column);
    }
    if (input_->scan && !eof_) scan_ = input_->scan->Open(budget_, projection, contexts);
    decimal_product_ = BindDecimalProduct(*plan_);
    masked_reduction_ = SupportsMaskedReduction(*plan_);
    if (plan_->row_limit == 0) eof_ = true;
  }

#if defined(__APPLE__)
  uint64_t ReductionWorkingBytes() {
#else
  uint64_t ReductionWorkingBytes() const {
#endif
    const auto limit = budget_->state()->limit;
    if (!scan_ || !plan_->aggregate || !plan_->keys.empty()) return limit;
    const auto total = detail::ReductionWorkingBytes(*plan_, scan_->ReductionWorkingBytes(limit),
                                                   locals_.size(), limit);
#if defined(__APPLE__)
    bool fits = false;
    if (total < limit) {
      const auto& state = *budget_->state();
      std::lock_guard lock(state.ledger->mutex);
      fits = total < state.reservation - state.used;
    }
    if (fits) scan_->EnableAdaptiveIO();
#endif
    return total;
  }

  InvokeResult Invoke(QueryState& query, std::size_t index) {
    uint64_t remaining = 32768;
    ScanWork scan_work;
    InvokeResult result;
    do {
      result = InvokeBatch(query, index, remaining, scan_work);
    } while (scan_ && result == InvokeResult::Ready && remaining && scan_work.read_bytes);
    if (scan_ && remaining != 32768) query.Wake();
    return result;
  }

 private:
  InvokeResult InvokeBatch(QueryState& query, std::size_t index, uint64_t& remaining,
                           ScanWork& scan_work) {
    std::optional<Work> work;
    std::span<const Column> columns;
    Selection selection;
    uint64_t begin = 0, count = 0;
    {
      std::unique_lock lock(mutex_);
      if (output_->stopped) return InvokeResult::Finished;
      {
        std::lock_guard output_lock(output_->mutex);
        if (output_->failed) return InvokeResult::Cancelled;
      }
      DrainOrdered();
      if (!finished_ && eof_ && active_ == 0 && ordered_.empty()) {
        if (!groups_.empty()) {
          if (!merge_target_) PrepareMerge();
          if (parallel_merge_) {
            remaining = 0;
            return MergePartition(query, index, lock);
          }
          if (index != 0) return InvokeResult::Waiting;
          const auto result = FinishGroups();
          // Progress consumes this invocation; a full output queue must sleep.
          if (result == InvokeResult::Ready) remaining = 0;
          if (finished_) query.Wake();
          return result;
        }
        Finish();
        if (!finished_) return InvokeResult::OutputBlocked;
      }
      if (finished_) {
        std::lock_guard output_lock(output_->mutex);
        if (output_->failed) return InvokeResult::Cancelled;
        if (collect_ || output_->batch) return InvokeResult::OutputBlocked;
        output_->finished = true;
        output_->Notify();
        return InvokeResult::Finished;
      }
      if (!plan_->aggregate) {
        std::lock_guard output_lock(output_->mutex);
        if (!ordered_.available(index) || ordered_.full(output_->batch ? 1 : 0))
          return output_->batch ? InvokeResult::OutputBlocked : InvokeResult::Waiting;
      }
      if (scan_) {
        if (locals_[index].finished) return InvokeResult::Waiting;
      } else {
        work = Acquire(query, index);
        if (!work) return eof_ && active_ == 0 ? InvokeResult::Ready : InvokeResult::Waiting;
        if (!plan_->aggregate) ordered_.Reserve(index, next_ordinal_++, 1);
      }
      ++active_;
    }

    auto& local = locals_[index];
    bool reduced = false;
    if (scan_) {
      if (!plan_->predicates.empty() || !runtime_filters_.empty()) {
        scan_work.runtime_filters = runtime_filters_;
        scan_work.fused_reduction = decimal_product_.has_value() || masked_reduction_;
        scan_work.filter_plan = plan_.get();
        scan_work.scratch = &local.scratch;
        scan_work.selection = &local.selection;
      }
      auto next = scan_->Next(query, index, remaining, scan_work);
      if (next.status == ScanStatus::Skipped) {
        std::lock_guard lock(mutex_);
        if (!plan_->aggregate) {
          ordered_.Reserve(index, next.ordinal, next.rows);
          ordered_.Publish(index, {});
        }
        --active_;
        remaining -= std::min(remaining, next.rows);
        return InvokeResult::Ready;
      }
      if (next.status != ScanStatus::Ready) {
        {
          std::lock_guard lock(mutex_);
          --active_;
          if (next.status == ScanStatus::Finished) {
            local.finished = true;
            eof_ = ++finished_inputs_ == locals_.size();
          }
        }
        if (next.status == ScanStatus::Finished) query.Wake();
        if (next.status == ScanStatus::Yield) {
          scan_work.read_bytes = 0;
          return InvokeResult::Ready;
        }
        return InvokeResult::Waiting;
      }
      if (!next.rows || next.rows > remaining)
        throw EngineError(ErrorCode::Internal, "scan batch exceeds invocation row budget or is empty");
      count = next.rows;
      columns = next.columns;
      if (!plan_->aggregate) {
        std::lock_guard lock(mutex_);
        ordered_.Reserve(index, next.ordinal, count);
      }
      remaining -= count;
      bool borrowed_output = false;
      if (!next.selection && decimal_product_) {
        reduced = ReduceDecimal(local, columns, 0, count, index);
      } else if (!next.selection && masked_reduction_) {
        if (auto borrowed = scan_->BorrowOutput(index, count)) {
          const auto filters = columns;
          columns = *borrowed;
          reduced = ReduceMasked(local, filters, columns, 0, count);
          if (!reduced)
            selection = SelectRows(local.scratch, *plan_, filters, 0, count, local.selection);
          borrowed_output = true;
        }
      }
      if (!reduced && !borrowed_output && (next.selection || !plan_->predicates.empty())) {
        const auto selected = next.selection ? *next.selection :
            SelectRows(local.scratch, *plan_, columns, 0, count, local.selection);
        const auto hydrated = scan_->Hydrate(index, count, selected);
        columns = hydrated.columns;
        if (hydrated.compacted) count = selected.size();
        else selection = selected;
      }
    }
    if (!scan_) {
      columns = Columns(work->input);
      begin = work->begin;
      count = work->count;
      remaining -= count;
      if (decimal_product_) reduced = ReduceDecimal(local, columns, begin, count, index);
      else if (masked_reduction_) reduced = ReduceMasked(local, columns, columns, begin, count);
      if (!reduced) {
        const auto selected = SelectRows(local.scratch, *plan_, columns, begin, count, local.selection);
        if (!plan_->predicates.empty()) selection = selected;
      }
    }
    std::optional<Batch> result;
    if (!reduced) {
      if (!groups_.empty()) {
        AccumulateGroups(local.scratch, *plan_, columns, begin, count, selection, *groups_[index].state);
      } else if (plan_->aggregate) {
        if (local.accumulators.empty()) local.accumulators.resize(plan_->values.size());
        if (has_decimal_sums_ && local.decimals.empty()) local.decimals.resize(plan_->values.size());
        Accumulate(local.scratch, *plan_, columns, begin, count,
                   selection, local.accumulators, local.decimals);
      } else if (count && (!selection || !selection->empty())) {
        result = Project(budget_, resource_.get(), local.scratch, *plan_, columns,
                         begin, count, selection, output_->internal_sink);
      }
    }
    {
      std::lock_guard lock(mutex_);
      if (!plan_->aggregate) ordered_.Publish(index, std::move(result));
      --active_;
      // Finite scalar input needs no later invocation to discover EOF.
      if (collect_ && input_->table && plan_->aggregate && groups_.empty() &&
          active_ == 0 && current_ && table_index_ == input_->table->batches().size() &&
          position_ == current_->num_rows()) {
        eof_ = true;
        // Imported descriptors must not overlap the scalar output's budget peak.
        work.reset();
        current_.reset();
        Finish();
        return InvokeResult::Waiting;
      }
    }
    if (!scan_) query.Wake();
    return InvokeResult::Ready;
  }

  struct Local {
    explicit Local(std::pmr::memory_resource* resource)
        : scratch(resource), selection(resource), accumulators(resource), decimals(resource) {}
    KernelScratch scratch;
    std::pmr::vector<uint32_t> selection;
    std::pmr::vector<Accumulator> accumulators;
    std::pmr::vector<DecimalSum> decimals;
    bool finished = false;
  };
  bool ReduceDecimal(Local& local, std::span<const Column> columns, uint64_t begin,
                     uint64_t count, std::size_t context) {
    if (!count) return true;
    const auto& product = *decimal_product_;
    if (!scan_ && (!columns[product.left_column].value_width || !columns[product.right_column].value_width))
      return false;
    const auto ranges = BindRanges(*plan_, columns, begin);
    if (ranges.predicates != plan_->predicates.size()) return false;
    if (local.accumulators.empty()) local.accumulators.resize(1);
    if (local.decimals.empty()) local.decimals.resize(1);
    if (scan_) {
      auto factors = scan_->ReadNarrowDecimalOutput(context, count);
      if (!factors) return false;
      columns = *factors;
    }
    product.Accumulate(ranges, columns[product.left_column], columns[product.right_column],
                       begin, count, local.decimals[0], local.accumulators[0]);
    return true;
  }

  bool ReduceMasked(Local& local, std::span<const Column> filters,
                    std::span<const Column> output, uint64_t begin, uint64_t count) {
    if (!count) return true;
    // The pruned filter and output column indices occupy separate spaces.
    const auto& predicate = *plan_->predicates[0];
    const auto& value = *plan_->values[0]->left;
    const auto& p = filters[predicate.left->column];
    const auto& left = output[value.left->column];
    const auto& right = output[value.right->column];
    if (p.validity.size() || left.validity.size() || right.validity.size() ||
        p.value_width || left.value_width || right.value_width) return false;
    if (local.accumulators.empty()) local.accumulators.resize(1);
    const auto result = FilterSumInt64(p.values.data() + (p.offset + begin) * 8,
        left.values.data() + (left.offset + begin) * 8,
        right.values.data() + (right.offset + begin) * 8,
        count, predicate.right->value, predicate.op == Op::Less);
    local.accumulators[0].sum += result.sum;
    local.accumulators[0].count += result.count;
    return true;
  }
  struct Work {
    Batch input;
    uint64_t begin, count;
  };

  std::optional<Work> Acquire(QueryState& query, std::size_t context) {
    if (eof_) return {};
    if (!current_ || position_ == current_->num_rows()) {
      current_.reset();
      position_ = 0;
      if (input_->table) {
        if (table_index_ < input_->table->batches().size()) current_ = input_->table->batches()[table_index_++];
        else eof_ = true;
      } else if (input_->channel) {
        auto& channel = *input_->channel;
        bool consumed = false;
        {
          std::lock_guard channel_lock(channel.mutex);
          if (channel.batch) {
            current_ = std::move(channel.batch);
            channel.batch.reset();
            consumed = true;
          } else if (channel.finished) eof_ = true;
        }
        if (consumed) {
          if (current_->schema() != input_->schema)
            throw EngineError(ErrorCode::Internal, "stage output schema changed");
          query.Wake();
        } else if (!eof_) return {};
      } else {
        if (reading_) return {};
        if (!received_ready_) {
          reading_ = true;
          query.StartIO(context, [self = shared_from_this(), &query] {
            std::optional<Batch> batch;
            try { batch = self->input_->source->Next(); }
            catch (const EngineError& error) {
              if (error.code() != ErrorCode::Cancelled || !self->output_->stopped) throw;
            }
            if (batch && batch->schema() != self->input_->schema) {
              throw EngineError(ErrorCode::Type, "source batch schema changed");
            }
            {
              std::lock_guard lock(self->mutex_);
              self->received_ = std::move(batch);
              self->received_ready_ = true;
              self->reading_ = false;
            }
            query.Wake();
          });
          return {};
        }
        current_.swap(received_);
        received_ready_ = false;
        eof_ = !current_;
      }
      // A private channel already owns sealed storage on this query's budget;
      // importing it would reject narrow decimals and duplicate descriptors.
      if (current_ && !input_->channel) current_ = ImportBatch(budget_, resource_.get(), *current_);
    }
    if (eof_) return {};
    const auto count = std::min<uint64_t>(32768, current_->num_rows() - position_);
    Work work{*current_, position_, count};
    position_ += count;
    return work;
  }

  void DrainOrdered() {
    while (ordered_.front_ready()) {
      std::lock_guard output_lock(output_->mutex);
      const bool quota_met = plan_->row_limit && emitted_rows_ == *plan_->row_limit;
      if (output_->failed || (output_->batch && !quota_met)) return;
      auto batch = ordered_.Take();
      if (!batch || quota_met) continue;
      if (plan_->row_limit) {
        const auto rows = std::min(batch->num_rows(), *plan_->row_limit - emitted_rows_);
        if (rows != batch->num_rows())
          batch = output_->internal_sink ? MakeSinkBatch(budget_, batch->schema(), rows, Columns(*batch))
                                         : MakeBatch(budget_, batch->schema(), rows, Columns(*batch));
        emitted_rows_ += rows;
        if (emitted_rows_ == *plan_->row_limit) {
          eof_ = true;
          current_.reset();
          received_.reset();
          output_->limit_reached = true;
        }
      }
      if (collect_) collected_.push_back(std::move(*batch));
      else {
        output_->batch.emplace(std::move(*batch));
        output_->Notify();
      }
    }
  }

  void PrepareMerge() {
    std::size_t largest = 0;
    for (std::size_t i = 1; i < groups_.size(); ++i)
      if (groups_[i].state->size() > groups_[largest].state->size()) largest = i;
    merge_target_ = largest;
    // Expression/selection scratch is no longer used once all input settles.
    for (auto& local : locals_) {
      local.scratch = KernelScratch(resource_.get());
      std::pmr::vector<uint32_t>(resource_.get()).swap(local.selection);
    }
    for (auto& group : groups_) {
      auto& scratch = group.state->scratch;
      scratch = GroupScratch(scratch.ids.get_allocator().resource());
    }
    size_t to_merge = 0;
    for (size_t i = 0; i < groups_.size(); ++i)
      if (i != largest) to_merge += groups_[i].state->size();
    if (to_merge >= 32768) {
      const auto partitions = std::min<size_t>({8, groups_.size(), 1 + to_merge / 32768});
      parallel_merge_.emplace(resource_.get(), *plan_, groups_.size(), partitions);
    }
  }

  InvokeResult MergePartition(QueryState& query, size_t index, std::unique_lock<std::mutex>& lock) {
    auto& merge = *parallel_merge_;
    if (merge.sources_done < groups_.size()) {
      auto& source = merge.sources[index];
      if (source.done) return InvokeResult::Waiting;
      const auto& state = *groups_[index].state;
      const auto count = std::min<size_t>(32768, state.size() - source.offset);
      lock.unlock();
      state.Partition(source.offset, count, source.buckets);
      lock.lock();
      source.offset += count;
      if (source.offset == state.size()) {
        source.done = true;
        if (++merge.sources_done == groups_.size()) query.Wake();
      }
      return InvokeResult::Ready;
    }
    if (index >= merge.targets.size() || merge.cursors[index].source == groups_.size())
      return InvokeResult::Waiting;
    lock.unlock();
    merge.Merge(index, groups_);
    lock.lock();
    if (merge.cursors[index].source == groups_.size() && ++merge.targets_done == merge.targets.size()) {
      groups_.swap(merge.targets);
      parallel_merge_.reset();
      merge_target_ = 0;
      publish_partitions_ = true;
      merged_ = true;
      query.Wake();
    }
    return InvokeResult::Ready;
  }

  InvokeResult FinishGroups() {
    auto& target = *groups_[*merge_target_].state;
    if (!merged_) {
      std::size_t remaining = 32768;
      while (merge_source_ < groups_.size() && remaining) {
        if (merge_source_ == *merge_target_) { ++merge_source_; continue; }
        auto& source = *groups_[merge_source_].state;
        const auto count = std::min(remaining, source.size() - merge_offset_);
        target.Merge(source, merge_offset_, count);
        merge_offset_ += count;
        remaining -= count;
        if (merge_offset_ == source.size()) {
          groups_[merge_source_].Reset();
          ++merge_source_;
          merge_offset_ = 0;
        }
      }
      if (merge_source_ < groups_.size()) return InvokeResult::Ready;
      target.DropLookup();
      merged_ = true;
      return InvokeResult::Ready;
    }
    std::lock_guard output_lock(output_->mutex);
    if (output_->failed) return InvokeResult::Cancelled;
    if (output_->batch) return InvokeResult::OutputBlocked;
    const auto count = std::min<std::size_t>(32768, target.size() - group_output_);
    if (count) {
      auto batch = ReduceGroups(budget_, resource_.get(), *plan_, target, group_output_, count);
      group_output_ += count;
      if (collect_) collected_.push_back(std::move(batch));
      else output_->batch.emplace(std::move(batch));
    }
    if (group_output_ == target.size()) {
      groups_[*merge_target_].Reset();
      if (publish_partitions_ && *merge_target_ + 1 < groups_.size()) {
        ++*merge_target_;
        group_output_ = 0;
        output_->Notify();
        return InvokeResult::Ready;
      }
      if (collect_) {
        output_->table.emplace(MakeTable(plan_->schema, collected_resource_, std::move(collected_)));
        QUIXOTE_TRACE(task_trace::MarkQuery(task_trace::Kind::output_publish);)
      }
      finished_ = true;
    }
    output_->Notify();
    return InvokeResult::Ready;
  }

  void Finish() {
    std::lock_guard output_lock(output_->mutex);
    if (output_->batch || output_->failed) return;
    if (plan_->aggregate) {
      std::pmr::vector<Accumulator> merged(plan_->values.size(), resource_.get());
      std::pmr::vector<DecimalSum> decimals(resource_.get());
      if (has_decimal_sums_) decimals.resize(plan_->values.size());
      StringExtrema extrema(resource_.get());
      for (const auto& local : locals_) {
        for (std::size_t c = 0; c < local.accumulators.size(); ++c) {
          const auto& expr = *plan_->values[c];
          if (ExtendedAggregate(expr)) {
            MergeExtended(expr, merged[c], WideAggregate(expr) ? &decimals[c] : nullptr, extrema,
                          local.accumulators[c], WideAggregate(expr) ? &local.decimals[c] : nullptr,
                          local.scratch.extrema);
            continue;
          }
          merged[c].sum += local.accumulators[c].sum;
          if (plan_->values[c]->type.id() == TypeId::Decimal128) {
            if (local.accumulators[c].count > UINT64_MAX - merged[c].count)
              throw EngineError(ErrorCode::Invalid, "decimal sum row count overflow");
            decimals[c].Merge(local.decimals[c]);
          }
          merged[c].count += local.accumulators[c].count;
        }
      }
      // Final columns and their published descriptors overlap. Once all
      // partials are merged, their scratch and accumulators can be released.
      locals_.clear();
      auto batch = Reduce(budget_, resource_.get(), *plan_, merged, decimals, extrema);
      if (collect_) collected_.push_back(std::move(batch));
      else output_->batch.emplace(std::move(batch));
    }
    if (collect_) {
      output_->table.emplace(MakeTable(plan_->schema, collected_resource_, std::move(collected_)));
      QUIXOTE_TRACE(task_trace::MarkQuery(task_trace::Kind::output_publish);)
    }
    finished_ = true;
    output_->Notify();
  }

  std::shared_ptr<BudgetResource> resource_;
  std::shared_ptr<QueryBudget> budget_;
  std::shared_ptr<Input> input_;
  std::shared_ptr<const BoundPlan> plan_;
  std::shared_ptr<OutputState> output_;
  bool collect_;
  bool masked_reduction_ = false;
  std::optional<DecimalProduct> decimal_product_;
  bool has_decimal_sums_ = false;
  std::pmr::vector<Local> locals_;
  std::pmr::vector<GroupContext> groups_;
  std::optional<std::size_t> merge_target_;
  std::size_t merge_source_ = 0, merge_offset_ = 0, group_output_ = 0;
  std::optional<ParallelGroupMerge> parallel_merge_;
  bool merged_ = false, publish_partitions_ = false;
  std::unique_ptr<ScanState> scan_;
  std::pmr::vector<ScanKeyFilter> runtime_filters_;
  OrderedBatches ordered_;
  std::shared_ptr<BudgetResource> collected_resource_;
  std::pmr::vector<Batch> collected_;
  std::mutex mutex_;
  std::optional<Batch> current_, received_;
  std::size_t table_index_ = 0, active_ = 0;
  std::size_t finished_inputs_ = 0;
  uint64_t next_ordinal_ = 0;
  uint64_t position_ = 0;
  uint64_t emitted_rows_ = 0;
  bool eof_ = false, reading_ = false, received_ready_ = false, finished_ = false;
};
struct LazyPipeline {
  std::mutex mutex;
  QUIXOTE_TRACE(std::atomic<bool> trace_ready{false};)
  std::shared_ptr<Pipeline> value;
  ScanProjection projection{};
};
}  // namespace

static PreparedPipeline MakeStagePipeline(std::shared_ptr<Input> input, std::shared_ptr<const BoundPlan> plan,
    std::shared_ptr<OutputState> output, bool collect, std::size_t contexts, uint64_t limit,
    bool restrict_memory, std::shared_ptr<JoinFilters> filters = {}) {
  if (!plan->order.empty())
    return {MakeSortPipeline(std::move(input), std::move(plan), std::move(output), collect), limit};
  if (collect && input->table && !plan->predicates.empty() && !plan->aggregate && plan->keys.empty())
    return {MakeFilteredCollect(std::move(input), std::move(plan), std::move(output), contexts), limit, true};
  auto lazy = std::make_shared<LazyPipeline>();
  if (input->scan) {
    auto bound = std::make_shared<BoundPlan>(*plan);
    lazy->projection = PruneInput(*bound);
    lazy->projection.predicates = bound->predicates;
    lazy->projection.preserve_storage = output->internal_sink;
    plan = std::move(bound);
  }
  const auto reservation = restrict_memory ?
      Pipeline::InitialWorkingBytes(*input, *plan, lazy->projection, contexts, limit) : limit;
  return {[input = std::move(input), plan = std::move(plan), output = std::move(output),
          collect, contexts, lazy = std::move(lazy), restrict_memory, filters = std::move(filters)](QueryState& query, std::size_t index) {
    std::shared_ptr<Pipeline> pipeline;
    {
      QUIXOTE_TRACE(task_trace::InitializationScope initialization(
          !lazy->trace_ready.load(std::memory_order_relaxed));)
      std::lock_guard lock(lazy->mutex);
      if (!lazy->value) {
        QUIXOTE_TRACE(task_trace::Mark(task_trace::Kind::initialization_owner);)
        auto budget = query.budget();
        auto resource = std::make_shared<BudgetResource>(budget);
        auto created = std::allocate_shared<Pipeline>(
            ResourceAllocator<Pipeline, Pipeline::AllocationBytes()>(resource),
            resource, std::move(budget), input, plan, output, collect, contexts, lazy->projection, filters.get());
        QUIXOTE_TRACE(task_trace::Mark(task_trace::Kind::initialization_constructed);)
        if (restrict_memory && input->scan) query.RestrictWorkingMemory(created->ReductionWorkingBytes());
        if (input->source) {
          if (!input->ClaimSource()) throw EngineError(ErrorCode::Invalid, "stream input has already been executed");
          output->source_claimed = true;
        }
        lazy->value = std::move(created);
        QUIXOTE_TRACE(task_trace::Mark(task_trace::Kind::initialization_built);
          lazy->trace_ready.store(true, std::memory_order_relaxed);)
      }
      pipeline = lazy->value;
    }
    // Internal output slots are not the public cancellation target. Recheck
    // after lazy initialization before starting any source I/O.
    if (output->internal_sink && query.IsTerminal()) return InvokeResult::Cancelled;
    return pipeline->Invoke(query, index);
  }, reservation};
}

namespace {
// A subtree occupies a contiguous range ending at its consumer. This lets a
// limit stop exactly its own inputs, including either branch of a nested join.
struct Stage {
  Invocation invoke;
  std::shared_ptr<OutputState> output;
  std::size_t begin;
  std::shared_ptr<BatchSource> source;
  std::shared_ptr<std::atomic<bool>> build_gate;
};
std::shared_ptr<OutputState> Channel() {
  auto channel = std::make_shared<OutputState>();
  channel->internal_sink = true;
  return channel;
}
// Pruning can suppress evaluation of both predicates and projected payloads.
// Cross only a single non-throwing projection/filter stage on the file input.
bool SafeProbeExpression(const BoundExpr& e) {
  switch (e.op) {
    case Op::Column: case Op::Literal: return true;
    case Op::And: case Op::Or: case Op::Equal: case Op::NotEqual: case Op::Less: case Op::LessEqual:
    case Op::Not: case Op::IsNull: case Op::IsNotNull: case Op::IsIn:
      return SafeProbeExpression(*e.left) && (!e.right || SafeProbeExpression(*e.right));
    default: return false;
  }
}

std::shared_ptr<JoinFilters> BindRuntimeFilters(const JoinPlan& join) {
  const auto& plan = *join.left.plan;
  if ((join.type != JoinType::Inner && join.type != JoinType::LeftSemi) ||
      !join.left.input->scan || plan.upstream || plan.aggregate || plan.row_limit || !plan.order.empty())
    return {};
  for (const auto& expr : plan.predicates) if (!SafeProbeExpression(*expr)) return {};
  for (const auto& expr : plan.values) if (!SafeProbeExpression(*expr)) return {};
  std::shared_ptr<JoinFilters> filters;
  for (size_t k = 0; k < join.left_keys.size(); ++k) {
    const auto& e = *plan.values[join.left_keys[k]];
    if (e.op != Op::Column || (e.type != Type::Int64 && e.type != Type::Int32 && e.type != Type::Date32))
      continue;
    if (!filters) filters = std::make_shared<JoinFilters>();
    filters->push_back({k, e.column, {}});
  }
  return filters;
}

void AppendStages(std::vector<Stage>& stages, std::shared_ptr<Input> input,
    std::shared_ptr<const BoundPlan> plan, std::shared_ptr<OutputState> output,
    bool collect, std::size_t contexts, uint64_t limit, std::shared_ptr<JoinFilters> filters = {}) {
  const auto begin = stages.size();
  if (auto join = input->join) {
    auto left = Channel(), right = Channel(), joined = Channel();
    auto built = std::make_shared<std::atomic<bool>>(false);
    auto probe_filters = BindRuntimeFilters(*join);
    AppendStages(stages, join->left.input, join->left.plan, left, false, contexts, limit, probe_filters);
    stages.back().build_gate = built;
    AppendStages(stages, join->right.input, join->right.plan, right, false, contexts, limit);
    stages.push_back({MakeJoinPipeline(join, left, right, joined, built, contexts, std::move(probe_filters)), joined, begin});
    input = std::make_shared<Input>(join->schema, joined);
  }
  std::vector<std::shared_ptr<const BoundPlan>> plans;
  for (auto stage = plan; stage; stage = stage->upstream) plans.push_back(stage);
  for (auto it = plans.rbegin(); it != plans.rend(); ++it) {
    auto stage = *it;
    const auto next = std::next(it);
    // Keep larger sorts on the resumable merge path. Small limits fit in one sort run.
    const auto k = next == plans.rend() ? 0 : (*next)->row_limit.value_or(0);
    if (!stage->order.empty() && k && k <= RowOrder::run_rows) {
      auto top = std::make_shared<BoundPlan>(*stage);
      top->row_limit = k;
      stage = std::move(top);
      ++it;
    }
    const bool last = *it == plan;
    auto destination = last ? output : Channel();
    if ((*it)->row_limit == 0)
      for (auto j = begin; j < stages.size(); ++j) stages[j].output->stopped = true;
    auto prepared = MakeStagePipeline(input, stage, destination, last && collect,
                                      contexts, limit, false, filters);
    stages.push_back({std::move(prepared.invoke), destination, begin, input->source});
    input = std::make_shared<Input>((*it)->schema, destination);
  }
}
}  // namespace

PreparedPipeline MakePipeline(std::shared_ptr<Input> input, std::shared_ptr<const BoundPlan> plan,
    std::shared_ptr<OutputState> output, bool collect, std::size_t contexts, uint64_t limit) {
  if (!plan->upstream && !input->join) {
    auto pipeline = MakeStagePipeline(input, std::move(plan), output, collect, contexts, limit, true);
    if (input->source) pipeline.cancel_sources = [source = input->source, output] {
      if (output->source_claimed) source->RequestCancel();
    };
    return pipeline;
  }
  auto stages = std::make_shared<std::vector<Stage>>();
  AppendStages(*stages, input, plan, output, collect, contexts, limit);
  auto cancel = [graph = std::weak_ptr(stages)] {
    const auto stages = graph.lock();
    if (!stages) return;
    for (const auto& stage : *stages)
      if (stage.source && stage.output->source_claimed) stage.source->RequestCancel();
  };
  return {[stages](QueryState& query, std::size_t index) {
    if (query.IsTerminal()) return InvokeResult::Cancelled;
    for (auto i = stages->size(); i-- > 0;) {
      const auto& stage = (*stages)[i];
      const bool last = i + 1 == stages->size();
      if (stage.build_gate && !*stage.build_gate) { i = stage.begin; continue; }
      if (stage.output->stopped) continue;
      {
        std::lock_guard lock(stage.output->mutex);
        if (stage.output->finished) {
          if (last) return InvokeResult::Finished;
          continue;
        }
      }
      const auto result = stage.invoke(query, index);
      if (stage.output->limit_reached.exchange(false)) {
        for (auto j = stage.begin; j < i; ++j) {
          auto& previous = (*stages)[j];
          previous.output->stopped = true;
          std::optional<Batch> discard;
          bool finished;
          {
            std::lock_guard lock(previous.output->mutex);
            finished = previous.output->finished;
            discard.swap(previous.output->batch);
          }
          if (previous.source && previous.output->source_claimed && !finished)
            previous.source->RequestCancel();
        }
        query.Wake();
      }
      if (!last && stage.output->sink_wake.exchange(false)) query.Wake();
      if (result == InvokeResult::Ready || result == InvokeResult::Cancelled) return result;
      if (last && result == InvokeResult::Finished) return result;
      if (query.IsTerminal()) return InvokeResult::Cancelled;
      // A context waiting to publish must remain available when the output
      // slot opens or the preceding range finishes. Skip its input stages.
      if (result == InvokeResult::OutputBlocked) { i = stage.begin; continue; }
      // At a subtree boundary the next stage belongs to a sibling. A channel
      // wait can fall through, but a context with a pending read must yield.
      if (result == InvokeResult::Waiting && i == stage.begin && i != 0 &&
          query.HasOutstandingIO(index)) return InvokeResult::Waiting;
    }
    return InvokeResult::Waiting;
  }, limit, false, std::move(cancel)};
}
}  // namespace quixote::detail
