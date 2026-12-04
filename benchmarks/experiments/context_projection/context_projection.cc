// SPDX-License-Identifier: MIT
#include "context_projection.h"
#include "masked_projection.h"
#include "task_trace.h"
#include "table_input.h"
#include <algorithm>
#include <array>
#include <atomic>

namespace quixote::detail {
namespace {
// Each invocation selects and materializes at most 64K input rows. Only
// completion shares a lock; mutable kernel state is contextual.
class ContextProjection {
 public:
  ContextProjection(std::shared_ptr<BudgetResource> resource,
      std::shared_ptr<QueryBudget> budget, const Input& input,
      std::shared_ptr<const BoundPlan> plan, std::shared_ptr<OutputState> output,
      std::size_t contexts)
      : resource_(std::move(resource)), budget_(std::move(budget)),
        output_resource_(std::make_shared<BudgetResource>(budget_)),
        plan_(std::move(plan)), output_(std::move(output)),
        input_(budget_->state()->ledger, *input.table, resource_.get()),
        inputs_(resource_.get()), chunks_(resource_.get()), locals_(resource_.get()) {
    inputs_.reserve(input_.table().batches().size());
    for (const auto& batch : input_.table().batches()) {
      if (batch.num_rows() == 0) continue;
      const auto columns = Columns(batch);
      const auto& predicate = columns[plan_->predicates[0]->left->column];
      const auto& left = columns[plan_->values[0]->left->column];
      const auto& right = columns[plan_->values[0]->right->column];
      inputs_.push_back({predicate.values.data() + predicate.offset * 8,
                        left.values.data() + left.offset * 8,
                        right.values.data() + right.offset * 8});
      for (uint64_t begin = 0; begin < batch.num_rows();) {
        const auto rows = std::min<uint64_t>(65536, batch.num_rows() - begin);
        chunks_.push_back({inputs_.size() - 1, begin, rows, 0, 0});
        begin += rows;
      }
    }
    locals_.reserve(contexts);
    const auto each = chunks_.size() / contexts, extra = chunks_.size() % contexts;
    for (std::size_t i = 0, begin = 0; i < contexts; ++i) {
      auto& local = locals_.emplace_back(resource_.get());
      local.first = begin;
      local.last = begin + each + (i < extra);
      local.window_last = WindowEnd(begin, local.last);
      std::size_t maximum_words = 0, windows = 0;
      while (begin < local.last) {
        const auto end = WindowEnd(begin, local.last);
        std::size_t words = 0;
        for (; begin < end; ++begin) {
          auto& chunk = chunks_[begin];
          chunk.mask = words;
          words += chunk.rows / 64 + (chunk.rows % 64 != 0);
        }
        maximum_words = std::max(maximum_words, words);
        ++windows;
      }
      local.masks.resize(maximum_words);
      local.batches.reserve(windows);
    }
  }

  InvokeResult Invoke(std::size_t index) {
    auto& local = locals_[index];
    if (local.done) return InvokeResult::Waiting;
    uint64_t selected = 0;
    for (auto i = local.first; i < local.window_last; ++i) {
      auto& chunk = chunks_[i];
      const auto& predicate = *plan_->predicates[0];
      chunk.selected = SelectInt64Masks(
          inputs_[chunk.batch].predicate + chunk.begin * 8,
          chunk.rows, predicate.right->value, predicate.op == Op::Less,
          local.masks.data() + chunk.mask);
      selected += chunk.selected;
    }
    if (selected) {
      auto values = MutableBuffer::Allocate(budget_, CheckedSize(selected, 8));
      uint64_t written = 0;
      for (auto i = local.first; i < local.window_last; ++i) {
        const auto& chunk = chunks_[i];
        if (!chunk.selected) continue;
        const auto& input = inputs_[chunk.batch];
        AddMaskedInt64(input.left + chunk.begin * 8,
            input.right + chunk.begin * 8, chunk.rows,
            local.masks.data() + chunk.mask, chunk.selected,
            values.data() + written * 8);
        written += chunk.selected;
      }
      const std::array<Column, 1> columns{{{std::move(values).Freeze(), {}, 0}}};
      local.batches.push_back(MakeBatch(budget_, plan_->schema, selected, columns));
    }
    return NextWindow(local);
  }

 private:
  struct InputColumns {
    const std::byte* predicate;
    const std::byte* left;
    const std::byte* right;
  };
  struct Chunk {
    std::size_t batch;
    uint64_t begin, rows;
    std::size_t mask;
    uint64_t selected;
  };
  struct Local {
    explicit Local(std::pmr::memory_resource* resource) : masks(resource), batches(resource) {}
    std::size_t first = 0, last = 0, window_last = 0;
    bool done = false;
    std::pmr::vector<uint64_t> masks;
    std::pmr::vector<Batch> batches;
  };
  std::size_t WindowEnd(std::size_t first, std::size_t last) const {
    uint64_t remaining = 65536;
    while (first < last && chunks_[first].rows <= remaining) {
      remaining -= chunks_[first].rows;
      ++first;
    }
    return first;
  }
  InvokeResult NextWindow(Local& local) {
    if (local.window_last == local.last) return Complete(local);
    local.first = local.window_last;
    local.window_last = WindowEnd(local.first, local.last);
    return InvokeResult::Ready;
  }
  InvokeResult Complete(Local& local) {
    local.done = true;
    std::lock_guard lock(finish_mutex_);
    if (++finished_ == locals_.size()) {
      std::pmr::vector<Batch> batches(output_resource_.get());
      for (auto& part : locals_)
        for (auto& batch : part.batches) batches.push_back(batch);
      std::lock_guard output_lock(output_->mutex);
      if (!output_->failed) {
        output_->table.emplace(MakeTable(plan_->schema, output_resource_, std::move(batches)));
        QUIXOTE_TRACE(task_trace::MarkQuery(task_trace::Kind::output_publish);)
        output_->Notify();
      }
    }
    // Admission remains reserved until the caller transfers the collected table.
    return InvokeResult::Waiting;
  }
  std::shared_ptr<BudgetResource> resource_;
  std::shared_ptr<QueryBudget> budget_;
  std::shared_ptr<BudgetResource> output_resource_;
  std::shared_ptr<const BoundPlan> plan_;
  std::shared_ptr<OutputState> output_;
  TableInputLease input_;
  std::pmr::vector<InputColumns> inputs_;
  std::pmr::vector<Chunk> chunks_;
  std::pmr::vector<Local> locals_;
  std::mutex finish_mutex_;
  std::size_t finished_ = 0;
};
}

Invocation MakeContextProjection(std::shared_ptr<Input> input,
    std::shared_ptr<const BoundPlan> plan, std::shared_ptr<OutputState> output,
    std::size_t contexts, std::shared_ptr<std::pmr::memory_resource> upstream) {
  struct Lazy {
    explicit Lazy(std::shared_ptr<std::pmr::memory_resource> allocator)
        : upstream(std::move(allocator)) {}
    enum class Phase { Pending, Building, Ready };
    std::atomic<Phase> phase{Phase::Pending};
    std::shared_ptr<ContextProjection> value;
    std::shared_ptr<std::pmr::memory_resource> upstream;
  };
  return [input = std::move(input), plan = std::move(plan), output = std::move(output),
          contexts, lazy = std::make_shared<Lazy>(std::move(upstream))](QueryState& query, std::size_t index) {
    if (lazy->phase.load(std::memory_order_acquire) != Lazy::Phase::Ready) {
      {
        QUIXOTE_TRACE(task_trace::InitializationScope initialization(true);)
        auto pending = Lazy::Phase::Pending;
        if (!lazy->phase.compare_exchange_strong(pending, Lazy::Phase::Building,
                std::memory_order_relaxed)) return InvokeResult::Waiting;
        QUIXOTE_TRACE(task_trace::Mark(task_trace::Kind::initialization_owner);)
        auto budget = query.budget();
        auto resource = std::make_shared<BudgetResource>(budget, lazy->upstream);
        lazy->value = std::allocate_shared<ContextProjection>(ResourceAllocator<ContextProjection>(resource),
            resource, std::move(budget), *input, plan, output, contexts);
        QUIXOTE_TRACE(task_trace::Mark(task_trace::Kind::initialization_built);)
        lazy->phase.store(Lazy::Phase::Ready, std::memory_order_release);
      }
      // Wake also covers a follower that has not yet returned Waiting.
      query.Wake();
    }
    return lazy->value->Invoke(index);
  };
}
}
