// SPDX-License-Identifier: MIT
#include "context_collect.h"
#include "../../../src/table_input.h"
#include "../../../src/task_trace.h"
#include <algorithm>

namespace quixote::detail {
namespace {
constexpr uint64_t kRowsPerInvocation = 32768;

uint64_t ScratchSlots(const BoundExpr& expr, uint64_t cap) {
  if (expr.op == Op::Literal || expr.op == Op::Column || !cap) return 0;
  WorkingBound count(cap);
  count.Add(1);
  if (expr.left) count.Add(ScratchSlots(*expr.left, cap - count.bytes()));
  if (expr.right) count.Add(ScratchSlots(*expr.right, cap - count.bytes()));
  return count.bytes();
}

class ContextCollect {
 public:
  ContextCollect(std::shared_ptr<BudgetResource> resource,
      std::shared_ptr<QueryBudget> budget, const Input& input,
      std::shared_ptr<const BoundPlan> plan, std::shared_ptr<OutputState> output,
      std::size_t contexts)
      : resource_(std::move(resource)), budget_(std::move(budget)),
        output_resource_(std::make_shared<BudgetResource>(budget_)),
        plan_(std::move(plan)), output_(std::move(output)),
        input_(budget_->state()->ledger, *input.table, resource_.get()),
        locals_(resource_.get()) {
    locals_.reserve(contexts);
    const auto each = input_.table().num_rows() / contexts;
    const auto extra = input_.table().num_rows() % contexts;
    const auto batches = input_.table().batches();
    std::size_t batch = 0;
    uint64_t begin = 0;
    for (std::size_t i = 0; i < contexts; ++i) {
      auto& local = locals_.emplace_back(resource_.get());
      local.batch = batch;
      local.begin = begin;
      local.remaining = each + (i < extra);
      auto remaining = local.remaining;
      while (remaining) {
        const auto count = std::min(remaining, batches[batch].num_rows() - begin);
        remaining -= count;
        begin += count;
        if (begin == batches[batch].num_rows()) { ++batch; begin = 0; }
      }
    }
  }

  uint64_t WorkingBytes() const {
    const auto limit = budget_->state()->limit;
    const auto rows = input_.table().num_rows();
    WorkingBound batches(limit);
    // Input boundaries, row quanta and context boundaries can each split output.
    batches.Add(input_.table().batches().size());
    batches.Add(rows / kRowsPerInvocation + (rows % kRowsPerInvocation != 0));
    batches.Add(locals_.size());
    if (batches.bytes() == limit) return limit;
    WorkingBound total(limit);
    for (const auto& field : plan_->schema.fields) {
      const auto bits = ValueBitWidth(field.type);
      if (bits != 1) total.Add(rows, bits / 8);
      else { total.Add(rows / 8); total.Add(batches.bytes()); }
      if (field.nullable) { total.Add(rows / 8); total.Add(batches.bytes()); }
    }
    WorkingBound columns(limit);
    columns.Add(plan_->values.size(), 3 * sizeof(Column));
    total.Add(batches.bytes(), columns.bytes());
    total.Add(locals_.size(), columns.bytes());
    // Local vector growth, or all local capacities plus the final exact merge.
    total.Add(batches.bytes(), 3 * sizeof(Batch));

    constexpr uint64_t slot_bytes = 3 * (sizeof(KernelScratch::Slot) +
        kRowsPerInvocation * (sizeof(int64_t) + sizeof(Int128)) +
        (kRowsPerInvocation + 7) / 8);
    const auto slot_cap = limit / slot_bytes + 1;
    uint64_t slots = 0;
    for (const auto& predicate : plan_->predicates)
      slots = std::max(slots, ScratchSlots(*predicate, slot_cap));
    for (const auto& value : plan_->values)
      slots = std::max(slots, ScratchSlots(*value, slot_cap));
    WorkingBound scratch(limit);
    scratch.Add(slots, slot_bytes);
    scratch.Add((kRowsPerInvocation + 7) / 8, 3);
    scratch.Add(kRowsPerInvocation, 3 * sizeof(uint32_t));
    total.Add(locals_.size(), scratch.bytes());
    return total.bytes();
  }

  InvokeResult Invoke(std::size_t index) {
    auto& local = locals_[index];
    if (local.done) return InvokeResult::Waiting;
    if (!local.remaining) return Complete(local);
    const auto batches = input_.table().batches();
    while (local.begin == batches[local.batch].num_rows()) {
      ++local.batch;
      local.begin = 0;
    }
    const auto& batch = batches[local.batch];
    const auto count = std::min({kRowsPerInvocation, local.remaining,
                                 batch.num_rows() - local.begin});
    const auto columns = Columns(batch);
    const auto selection = SelectRows(local.scratch, *plan_, columns,
        local.begin, count, local.selection);
    if (!selection.empty()) {
      local.batches.push_back(Project(budget_, resource_.get(), local.scratch,
          *plan_, columns, local.begin, count, Selection{selection}));
    }
    local.begin += count;
    local.remaining -= count;
    return local.remaining ? InvokeResult::Ready : Complete(local);
  }

 private:
  struct Local {
    explicit Local(std::pmr::memory_resource* resource)
        : scratch(resource), selection(resource), batches(resource) {}
    std::size_t batch = 0;
    uint64_t begin = 0, remaining = 0;
    bool done = false;
    KernelScratch scratch;
    std::pmr::vector<uint32_t> selection;
    std::pmr::vector<Batch> batches;
  };

  InvokeResult Complete(Local& local) {
    local.done = true;
    // The last context acquires all other contexts' completed output here.
    std::lock_guard lock(finish_mutex_);
    if (++finished_ == locals_.size()) {
      std::size_t count = 0;
      for (const auto& part : locals_) count += part.batches.size();
      std::pmr::vector<Batch> batches(output_resource_.get());
      batches.reserve(count);
      for (auto& part : locals_) {
        for (auto& batch : part.batches) batches.push_back(std::move(batch));
        part.batches.clear();
      }
      auto table = MakeTable(plan_->schema, output_resource_, std::move(batches));
      std::lock_guard output_lock(output_->mutex);
      if (!output_->failed) {
        output_->table.emplace(std::move(table));
        QUIXOTE_TRACE(task_trace::MarkQuery(task_trace::Kind::output_publish);)
        output_->Notify();
      }
    }
    // Collection transfers held storage before releasing admission.
    return InvokeResult::Waiting;
  }

  std::shared_ptr<BudgetResource> resource_;
  std::shared_ptr<QueryBudget> budget_;
  std::shared_ptr<BudgetResource> output_resource_;
  std::shared_ptr<const BoundPlan> plan_;
  std::shared_ptr<OutputState> output_;
  TableInputLease input_;
  std::pmr::vector<Local> locals_;
  std::mutex finish_mutex_;
  std::size_t finished_ = 0;
};
}

Invocation MakeContextCollect(std::shared_ptr<Input> input,
    std::shared_ptr<const BoundPlan> plan, std::shared_ptr<OutputState> output,
    std::size_t contexts) {
  struct Lazy {
    enum class Phase { Pending, Building, Ready };
    std::atomic<Phase> phase{Phase::Pending};
    std::shared_ptr<ContextCollect> value;
  };
  return [input = std::move(input), plan = std::move(plan), output = std::move(output),
          contexts, lazy = std::make_shared<Lazy>()](QueryState& query, std::size_t index) {
    if (lazy->phase.load(std::memory_order_acquire) != Lazy::Phase::Ready) {
      {
        QUIXOTE_TRACE(task_trace::InitializationScope initialization(true);)
        auto pending = Lazy::Phase::Pending;
        if (!lazy->phase.compare_exchange_strong(pending, Lazy::Phase::Building,
                std::memory_order_relaxed)) return InvokeResult::Waiting;
        QUIXOTE_TRACE(task_trace::Mark(task_trace::Kind::initialization_owner);)
        auto budget = query.budget();
        auto resource = std::make_shared<BudgetResource>(budget);
        auto created = std::allocate_shared<ContextCollect>(ResourceAllocator<ContextCollect>(resource),
            resource, std::move(budget), *input, plan, output, contexts);
        query.RestrictWorkingMemory(created->WorkingBytes());
        lazy->value = std::move(created);
        QUIXOTE_TRACE(task_trace::Mark(task_trace::Kind::initialization_built);)
        lazy->phase.store(Lazy::Phase::Ready, std::memory_order_release);
      }
      query.Wake();
    }
    return lazy->value->Invoke(index);
  };
}
}
