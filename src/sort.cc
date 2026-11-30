// SPDX-License-Identifier: Apache-2.0
#include "pipeline.h"
#include "sort.h"
#include "kernels_ext.h"

#include <algorithm>
#include <cstring>
#include <tuple>
#include "vendor/arrow/bit_util.h"

namespace quixote::detail {
namespace {
bool Valid(const Column& column, uint64_t row) {
  return !column.validity.size() || bits::GetBit(
      reinterpret_cast<const uint8_t*>(column.validity.data()), column.offset + row);
}

template <typename T>
T Load(const Column& column, uint64_t row) {
  T value;
  std::memcpy(&value, column.values.data() + (column.offset + row) * sizeof(T), sizeof(T));
  return value;
}

Int128 Value(Type type, const Column& column, uint64_t row) {
  switch (type.id()) {
    case TypeId::Boolean:
      return bits::GetBit(reinterpret_cast<const uint8_t*>(column.values.data()), column.offset + row);
    case TypeId::Int32:
    case TypeId::Date32: return Load<int32_t>(column, row);
    case TypeId::Decimal128:
      if (column.value_width == 4) return Load<int32_t>(column, row);
      if (column.value_width == 8) return Load<int64_t>(column, row);
      return Load<Int128>(column, row);
    case TypeId::Int64: return Load<int64_t>(column, row);
  }
  throw EngineError(ErrorCode::Internal, "unsupported sort type");
}

class SortState {
 public:
  SortState(std::shared_ptr<BudgetResource> resource, std::shared_ptr<QueryBudget> budget,
      std::shared_ptr<Input> input, std::shared_ptr<const BoundPlan> plan,
      std::shared_ptr<OutputState> output, bool collect)
      : resource_(std::move(resource)), budget_(std::move(budget)), input_(std::move(input)),
        plan_(std::move(plan)), output_(std::move(output)), collect_(collect),
        batches_(resource_.get()), order_(resource_.get()), best_(resource_.get()),
        collected_resource_(std::make_shared<BudgetResource>(budget_)),
        collected_(collected_resource_.get()) {
    if (!input_->channel) throw EngineError(ErrorCode::Internal, "sort requires a stage channel");
  }

  InvokeResult Invoke(QueryState& query) {
    if (query.IsTerminal()) return InvokeResult::Cancelled;
    if (output_->stopped) return InvokeResult::Finished;
    if (pending_) {
      KeepBest();
      return InvokeResult::Ready;
    }
    if (!input_finished_) {
      std::optional<Batch> batch;
      bool eof;
      {
        auto& source = *input_->channel;
        std::lock_guard lock(source.mutex);
        batch.swap(source.batch);
        eof = source.finished;
      }
      if (batch) {
        if (plan_->row_limit) {
          pending_.swap(batch);
          KeepBest();
          query.Wake();
          return InvokeResult::Ready;
        }
        const auto index = batches_.size();
        batches_.push_back(*batch);
        for (uint64_t row = 0; row < batch->num_rows(); ++row) order_.rows.push_back({index, row});
        query.Wake();
        return InvokeResult::Ready;
      }
      if (!eof) return InvokeResult::Waiting;
      if (plan_->row_limit) {
        const auto before = [this](const Winner& a, const Winner& b) { return Before(a, b); };
        std::sort_heap(best_.begin(), best_.end(), before);
        for (const auto& winner : best_) {
          order_.rows.push_back({batches_.size(), winner.row});
          batches_.push_back(winner.batch);
        }
        std::pmr::vector<Winner>(resource_.get()).swap(best_);
        sorted_ = true;
      }
      input_finished_ = true;
      return InvokeResult::Ready;
    }
    if (!sorted_) {
      std::size_t comparisons = 0;
      sorted_ = order_.Step([&](const SortRow& left, const SortRow& right) {
        if (++comparisons % 4096 == 0 && query.IsTerminal())
          throw EngineError(ErrorCode::Cancelled, "sort cancelled");
        return Before(Columns(batches_[left.batch]), left.row, Columns(batches_[right.batch]), right.row,
                      std::tie(left.batch, left.row) < std::tie(right.batch, right.row));
      });
      return InvokeResult::Ready;
    }

    {
      std::lock_guard lock(output_->mutex);
      if (output_->failed) return InvokeResult::Cancelled;
      if (output_->batch) return InvokeResult::OutputBlocked;
    }
    if (position_ < order_.rows.size()) {
      const auto count = std::min<std::size_t>(32768, order_.rows.size() - position_);
      auto batch = Materialize(count);
      position_ += count;
      std::lock_guard lock(output_->mutex);
      if (output_->failed) return InvokeResult::Cancelled;
      if (collect_) collected_.push_back(std::move(batch));
      else output_->batch.emplace(std::move(batch));
      output_->Notify();
      return InvokeResult::Ready;
    }
    // Foreign release callbacks and exported-buffer accounting can synchronously
    // pump cancellation, whose hook needs output_->mutex.
    batches_.clear();
    std::pmr::vector<Batch>(resource_.get()).swap(batches_);
    std::pmr::vector<SortRow>(resource_.get()).swap(order_.rows);
    if (query.IsTerminal()) return InvokeResult::Cancelled;
    if (collect_) {
      if (published_) return InvokeResult::Waiting;
      auto table = MakeTable(plan_->schema, collected_resource_, std::move(collected_));
      std::lock_guard lock(output_->mutex);
      if (output_->failed) return InvokeResult::Cancelled;
      output_->table.emplace(std::move(table));
      published_ = true;
      output_->Notify();
      return InvokeResult::Waiting;
    }
    {
      std::lock_guard lock(output_->mutex);
      if (output_->failed) return InvokeResult::Cancelled;
      output_->finished = true;
      output_->Notify();
    }
    query.Wake();
    return InvokeResult::Finished;
  }

 private:
  bool Before(std::span<const Column> a, uint64_t left, std::span<const Column> b, uint64_t right,
              bool earlier_ordinal) const {
    for (const auto& key : plan_->order) {
      const auto& ca = a[key.column];
      const auto& cb = b[key.column];
      const auto va = Valid(ca, left), vb = Valid(cb, right);
      if (va != vb) return key.nulls_first ? !va : va;
      if (!va) continue;
      const auto type = plan_->schema.fields[key.column].type;
      if (type == Type::Utf8 || type == Type::Float64) {
        auto cmp = type == Type::Utf8 ? StringAt(ca,left)->compare(*StringAt(cb,right)) :
                  FloatCompare(Load<double>(ca,left), Load<double>(cb,right));
        if (cmp) return key.descending ? cmp > 0 : cmp < 0;
        continue;
      }
      const auto av = Value(type, ca, left), bv = Value(type, cb, right);
      if (av != bv) return key.descending ? av > bv : av < bv;
    }
    return earlier_ordinal;
  }

  struct Winner {
    Batch batch;
    uint64_t row, batch_number;
  };
  bool Before(const Winner& a, const Winner& b) const {
    return Before(Columns(a.batch), a.row, Columns(b.batch), b.row,
                  std::tie(a.batch_number, a.row) < std::tie(b.batch_number, b.row));
  }

  void KeepBest() {
    const auto& batch = *pending_;
    const auto rows = batch.num_rows();
    const auto end = next_row_ + std::min<uint64_t>(rows - next_row_, RowOrder::run_rows);
    const auto columns = Columns(batch);
    const auto before = [this](const Winner& a, const Winner& b) { return Before(a, b); };
    for (uint64_t row = next_row_; row < end; ++row) {
      if (best_.size() == *plan_->row_limit) {
        const auto& worst = best_.front();
        // Input arrives in stable ordinal order, so a new tie always loses.
        if (!Before(columns, row, Columns(worst.batch), worst.row, false)) continue;
        std::pop_heap(best_.begin(), best_.end(), before);
        best_.pop_back();
      }
      best_.push_back({batch, row, batch_number_});
      std::push_heap(best_.begin(), best_.end(), before);
    }
    next_row_ = end;
    if (end == rows) {
      pending_.reset();
      next_row_ = 0;
      ++batch_number_;
    }
  }

  Batch Materialize(std::size_t count) {
    std::pmr::vector<Column> columns(resource_.get());
    for (std::size_t c = 0; c < plan_->schema.fields.size(); ++c) {
      const auto& field = plan_->schema.fields[c];
      if (field.type == Type::Utf8) {
        columns.push_back(MakeStrings(budget_,count,[&](size_t i) {
          const auto& row = order_.rows[position_+i];
          return StringAt(Columns(batches_[row.batch])[c],row.row);
        }));
        continue;
      }
      const auto width = ValueBitWidth(field.type) / 8;
      auto values = MutableBuffer::Allocate(budget_, field.type == Type::Boolean ?
          (count + 7) / 8 : CheckedSize(count, width));
      std::memset(values.data(), 0, values.size());
      MutableBuffer validity;
      if (field.nullable) {
        validity = MutableBuffer::Allocate(budget_, (count + 7) / 8);
        std::memset(validity.data(), 0, validity.size());
      }
      for (std::size_t i = 0; i < count; ++i) {
        const auto& row = order_.rows[position_ + i];
        const auto& source = Columns(batches_[row.batch])[c];
        if (!Valid(source, row.row)) continue;
        if (field.nullable) validity.data()[i / 8] |= std::byte(1 << (i % 8));
        if (field.type == Type::Boolean) {
          if (Value(field.type, source, row.row)) values.data()[i / 8] |= std::byte(1 << (i % 8));
        } else if (field.type.id() == TypeId::Decimal128 && source.value_width) {
          const auto value = Value(field.type, source, row.row);
          std::memcpy(values.data() + i * 16, &value, 16);
        } else {
          std::memcpy(values.data() + i * width, source.values.data() + (source.offset + row.row) * width, width);
        }
      }
      columns.push_back({std::move(values).Freeze(), std::move(validity).Freeze()});
    }
    return MakeBatch(budget_, plan_->schema, count, columns);
  }

  std::shared_ptr<BudgetResource> resource_;
  std::shared_ptr<QueryBudget> budget_;
  std::shared_ptr<Input> input_;
  std::shared_ptr<const BoundPlan> plan_;
  std::shared_ptr<OutputState> output_;
  bool collect_, input_finished_ = false, sorted_ = false, published_ = false;
  std::pmr::vector<Batch> batches_;
  RowOrder order_;
  std::pmr::vector<Winner> best_;
  std::optional<Batch> pending_;
  uint64_t batch_number_ = 0, next_row_ = 0;
  std::shared_ptr<BudgetResource> collected_resource_;
  std::pmr::vector<Batch> collected_;
  std::size_t position_ = 0;
};
}  // namespace

Invocation MakeSortPipeline(std::shared_ptr<Input> input, std::shared_ptr<const BoundPlan> plan,
    std::shared_ptr<OutputState> output, bool collect) {
  return [input = std::move(input), plan = std::move(plan), output = std::move(output), collect,
          state = std::shared_ptr<SortState>{}](QueryState& query, std::size_t index) mutable {
    // Only context zero accesses sort state; other contexts still run upstream work.
    if (index) return InvokeResult::Waiting;
    if (!state) {
      auto resource = std::make_shared<BudgetResource>(query.budget());
      state = std::allocate_shared<SortState>(ResourceAllocator<SortState>(resource),
          resource, query.budget(), input, plan, output, collect);
    }
    return state->Invoke(query);
  };
}
}  // namespace quixote::detail
