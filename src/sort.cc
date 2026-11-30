// SPDX-License-Identifier: Apache-2.0
#include "pipeline.h"
#include "sort.h"
#include "string_ops_view.h"
#include "kernels_ext.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <tuple>
#include <variant>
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
    case TypeId::Timestamp:
    case TypeId::Int64: return Load<int64_t>(column, row);
  }
  throw EngineError(ErrorCode::Internal, "unsupported sort type");
}

// Encode a low-cardinality compound ordering in one word. Batches retain the
// storage backing string_view keys until sorting and materialization finish.
class SortRanks {
 public:
  SortRanks(std::pmr::memory_resource* resource, const BoundPlan& plan)
      : fields_(resource), codes_(resource), bases_(resource), positions_(resource), scratch_(resource) {
    fields_.resize(plan.order.size());
  }

  static bool Supports(const BoundPlan& plan) {
    return plan.order.size() >= 2 && plan.order.size() <= 8 &&
        std::ranges::all_of(plan.order, [&](const auto& key) {
          const auto type = plan.schema.fields[key.column].type;
          return type == Type::Int64 || type.id() == TypeId::Timestamp || type == Type::Int32 || type == Type::Date32 || type.has_byte_offsets();
        });
  }

  bool Append(const BoundPlan& plan, const Batch& batch) {
    const auto base = codes_.size();
    bases_.push_back(base);
    codes_.resize(base + batch.num_rows());
    for (size_t k = 0; k < plan.order.size(); ++k) {
      const auto c = plan.order[k].column;
      const auto type = plan.schema.fields[c].type;
      const auto& column = Columns(batch)[c];
      auto& dictionary = fields_[k];
      const auto rows = batch.num_rows();
      auto encode = [&](Key value) -> Entry* {
        const auto [it, inserted] = dictionary.try_emplace(value, Entry{static_cast<uint8_t>(dictionary.size()), 0});
        return inserted && dictionary.size() > 254 ? nullptr : &it->second;
      };
      auto append = [&](size_t row, Entry* entry) {
        if (entry) ++entry->count;
        codes_[base + row] = (codes_[base + row] << 8) | (entry ? entry->code : 255);
      };
      if (type.has_byte_offsets()) {
        const StringColumnView view(column);
        Entry* entry = nullptr;
        StringValue previous;
        for (size_t row = 0; row < rows; ++row) {
          const auto value = view.Get(row);
          if (value != previous) {
            entry = value ? encode(*value) : nullptr;
            if (value && !entry) return false;
            previous = value;
          }
          append(row, entry);
        }
      } else {
        // Small integers often repeat throughout a batch. Cache their dictionary
        // entries; unordered_map keeps references valid across rehashes.
        std::array<Entry*, 256> small{};
        const auto* data = column.values.data();
        const auto* valid = column.validity.size() ? reinterpret_cast<const uint8_t*>(column.validity.data()) : nullptr;
        auto integers = [&]<typename T>() {
          for (size_t row = 0; row < rows; ++row) {
            const auto index = column.offset + row;
            Entry* entry = nullptr;
            if (!valid || bits::GetBit(valid, index)) {
              T value;
              std::memcpy(&value, data + index * sizeof(T), sizeof(T));
              const bool cached = static_cast<uint64_t>(value) < small.size();
              entry = cached ? small[value] : nullptr;
              if (!entry) {
                entry = encode(static_cast<int64_t>(value));
                if (!entry) return false;
                if (cached) small[value] = entry;
              }
            }
            append(row, entry);
          }
          return true;
        };
        const bool wide = type == Type::Int64 || type.id() == TypeId::Timestamp;
        const bool encoded = wide ? integers.template operator()<int64_t>() : integers.template operator()<int32_t>();
        if (!encoded) return false;
      }
    }
    return true;
  }

  void Finish(const BoundPlan& plan) {
    positions_.resize(fields_.size());
    for (size_t k = 0; k < fields_.size(); ++k) {
      const auto& field = fields_[k];
      std::array<Key, 254> sorted;
      size_t non_null = 0;
      for (const auto& [value, entry] : field) {
        sorted[entry.code] = value;
        non_null += entry.count;
      }
      auto end = sorted.begin() + field.size();
      std::sort(sorted.begin(), end);
      if (plan.order[k].descending) std::reverse(sorted.begin(), end);
      auto& positions = positions_[fields_.size() - 1 - k];
      positions[255] = plan.order[k].nulls_first ? 0 : non_null;
      size_t start = plan.order[k].nulls_first ? codes_.size() - non_null : 0;
      for (auto it = sorted.begin(); it != end; ++it) {
        const auto& entry = field.at(*it);
        positions[entry.code] = start;
        start += entry.count;
      }
    }
  }

  // Stable counting passes from the last column to the first preserve the
  // input ordinal for ties. Each invocation initializes or scatters one tile.
  bool Step(std::pmr::vector<SortRow>& rows) {
    constexpr size_t tile = 32768;
    if (scratch_.size() < rows.size()) {
      scratch_.reserve(rows.size());
      scratch_.resize(scratch_.size() + std::min(tile, rows.size() - scratch_.size()));
      if (scratch_.size() != rows.size()) return false;
    }
    auto& positions = positions_[pass_];
    const size_t end = offset_ + std::min(tile, rows.size() - offset_);
    for (; offset_ < end; ++offset_) {
      const auto row = rows[offset_];
      const auto code = codes_[bases_[row.batch] + row.row] >> (8 * pass_);
      scratch_[positions[code & 255]++] = row;
    }
    if (offset_ < rows.size()) return false;
    rows.swap(scratch_);
    offset_ = 0;
    return ++pass_ == positions_.size();
  }

 private:
  using Key = std::variant<int64_t, std::string_view>;
  struct Entry { uint8_t code; size_t count; };
  std::pmr::vector<std::pmr::unordered_map<Key, Entry>> fields_;
  std::pmr::vector<uint64_t> codes_;
  std::pmr::vector<size_t> bases_;
  std::pmr::vector<std::array<size_t, 256>> positions_;
  std::pmr::vector<SortRow> scratch_;
  size_t offset_ = 0, pass_ = 0;
};

class SortState {
 public:
  SortState(std::shared_ptr<BudgetResource> resource, std::shared_ptr<QueryBudget> budget,
      std::shared_ptr<Input> input, std::shared_ptr<const BoundPlan> plan,
      std::shared_ptr<OutputState> output, bool collect)
      : resource_(std::move(resource)), budget_(std::move(budget)), input_(std::move(input)),
        plan_(std::move(plan)), output_(std::move(output)), collect_(collect),
        batches_(resource_.get()), order_(resource_.get()), batch_numbers_(resource_.get()), buffered_(resource_.get()),
        collected_resource_(std::make_shared<BudgetResource>(budget_)),
        collected_(collected_resource_.get()) {
    heap_ = plan_->row_limit && *plan_->row_limit <= RowOrder::run_rows;
    if (!heap_ && SortRanks::Supports(*plan_)) ranks_.emplace(resource_.get(), *plan_);
    if (!input_->channel) throw EngineError(ErrorCode::Internal, "sort requires a stage channel");
  }

  InvokeResult Invoke(QueryState& query) {
    if (query.IsTerminal()) return InvokeResult::Cancelled;
    if (output_->stopped) return InvokeResult::Finished;
    if (!pending_ && !buffered_.empty()) {
      pending_.emplace(buffered_[buffered_index_++]);
      if (buffered_index_ == buffered_.size())
        std::pmr::vector<Batch>(resource_.get()).swap(buffered_);
    }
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
        if (plan_->row_limit && !heap_) {
          // A large limit may cover most of the input. Keep the ordinary row
          // index while it fits in two runs of k, then replay that prefix into
          // the heap in arrival order. Subtract to avoid doubling a uint64 limit.
          const auto rows = order_.rows.size() + batch->num_rows();
          const auto limit = *plan_->row_limit;
          if (rows > limit && rows - limit > limit) {
            heap_ = true;
            ranks_.reset();
            std::pmr::vector<SortRow>(resource_.get()).swap(order_.rows);
            if (!batches_.empty()) {
              buffered_.swap(batches_);
              buffered_.push_back(*batch);
              query.Wake();
              return InvokeResult::Ready;
            }
          }
        }
        if (heap_) {
          pending_.swap(batch);
          KeepBest();
          query.Wake();
          return InvokeResult::Ready;
        }
        const auto index = batches_.size();
        batches_.push_back(*batch);
        if (ranks_ && !ranks_->Append(*plan_, *batch)) ranks_.reset();
        for (uint64_t row = 0; row < batch->num_rows(); ++row) order_.rows.push_back({index, row});
        query.Wake();
        return InvokeResult::Ready;
      }
      if (!eof) return InvokeResult::Waiting;
      heap_size_ = order_.rows.size();
      if (order_.rows.size() < RowOrder::run_rows) ranks_.reset();
      if (ranks_) ranks_->Finish(*plan_);
      input_finished_ = true;
      return InvokeResult::Ready;
    }
    if (!sorted_) {
      if (heap_) {
        const auto before = [this](SortRow a, SortRow b) { return BeforeWinner(a, b); };
        const size_t stop = heap_size_ - std::min(heap_size_, RowOrder::run_rows);
        while (heap_size_ > stop) {
          std::pop_heap(order_.rows.begin(), order_.rows.begin() + heap_size_, before);
          --heap_size_;
        }
        sorted_ = heap_size_ == 0;
      } else if (ranks_) {
        sorted_ = ranks_->Step(order_.rows);
        if (sorted_) ranks_.reset();
      } else {
        std::size_t comparisons = 0;
        sorted_ = order_.Step([&](const SortRow& left, const SortRow& right) {
          if (++comparisons % 4096 == 0 && query.IsTerminal())
            throw EngineError(ErrorCode::Cancelled, "sort cancelled");
          return Before(Columns(batches_[left.batch]), left.row, Columns(batches_[right.batch]), right.row,
                        std::tie(left.batch, left.row) < std::tie(right.batch, right.row));
        });
      }
      return InvokeResult::Ready;
    }

    {
      std::lock_guard lock(output_->mutex);
      if (output_->failed) return InvokeResult::Cancelled;
      if (output_->batch) return InvokeResult::OutputBlocked;
    }
    const size_t output_rows = std::min<uint64_t>(plan_->row_limit.value_or(UINT64_MAX), order_.rows.size());
    if (position_ < output_rows) {
      const auto count = std::min<std::size_t>(32768, output_rows - position_);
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
    std::pmr::vector<uint64_t>(resource_.get()).swap(batch_numbers_);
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
      if (type.has_byte_offsets() || type == Type::Float64) {
        auto cmp = type.has_byte_offsets() ? StringAt(ca,left)->compare(*StringAt(cb,right)) :
                  FloatCompare(Load<double>(ca,left), Load<double>(cb,right));
        if (cmp) return key.descending ? cmp > 0 : cmp < 0;
        continue;
      }
      const auto av = Value(type, ca, left), bv = Value(type, cb, right);
      if (av != bv) return key.descending ? av > bv : av < bv;
    }
    return earlier_ordinal;
  }

  bool BeforeWinner(SortRow a, SortRow b) const {
    return Before(Columns(batches_[a.batch]), a.row, Columns(batches_[b.batch]), b.row,
                  std::tie(batch_numbers_[a.batch], a.row) < std::tie(batch_numbers_[b.batch], b.row));
  }

  void KeepBest() {
    const auto& batch = *pending_;
    const auto rows = batch.num_rows();
    const auto end = next_row_ + std::min<uint64_t>(rows - next_row_, RowOrder::run_rows);
    const auto columns = Columns(batch);
    const auto before = [this](SortRow a, SortRow b) { return BeforeWinner(a, b); };
    uint64_t row = next_row_;
    auto& heap = order_.rows;
    // Sift only row indexes. A slot changes its owning batch reference once
    // when a new winner replaces the previous occupant.
    while (row < end && heap.size() < *plan_->row_limit) {
      heap.push_back({batches_.size(), row++});
      batches_.push_back(batch);
      batch_numbers_.push_back(batch_number_);
      std::push_heap(heap.begin(), heap.end(), before);
    }
    auto replace = [&] {
      std::pop_heap(heap.begin(), heap.end(), before);
      const auto slot = heap.back().batch;
      batches_[slot] = batch;
      batch_numbers_[slot] = batch_number_;
      heap.back().row = row++;
      std::push_heap(heap.begin(), heap.end(), before);
    };
    if (row < end) {
      const auto& key = plan_->order.front();
      const auto type = plan_->schema.fields[key.column].type;
      if (plan_->order.size() == 1 && type != Type::Boolean && type != Type::Float64 && !type.has_byte_offsets()) {
        // Compare against one cached cutoff until a candidate displaces it.
        // An equal value arrives later than every row in the heap.
        const auto& incoming = columns[key.column];
        auto screen = [&]<class Lane>() {
          const auto* data = incoming.values.data();
          const auto* valid = incoming.validity.size() ?
              reinterpret_cast<const uint8_t*>(incoming.validity.data()) : nullptr;
          while (row < end) {
            const auto worst = heap.front();
            const auto& cutoff = Columns(batches_[worst.batch])[key.column];
            const bool has_cutoff = Valid(cutoff, worst.row);
            const auto threshold = has_cutoff ? Value(type, cutoff, worst.row) : 0;
            for (; row < end; ++row) {
              const bool present = !valid || bits::GetBit(valid, incoming.offset + row);
              if (present != has_cutoff) {
                if (key.nulls_first != present) break;
              } else if (present) {
                Lane value;
                std::memcpy(&value, data + (incoming.offset + row) * sizeof(Lane), sizeof(value));
                if (key.descending ? value > threshold : value < threshold) break;
              }
            }
            if (row < end) replace();
          }
        };
        if (type == Type::Int32 || type == Type::Date32 || incoming.value_width == 4)
          screen.template operator()<int32_t>();
        else if (type == Type::Int64 || type.id() == TypeId::Timestamp || incoming.value_width == 8)
          screen.template operator()<int64_t>();
        else screen.template operator()<Int128>();
      } else {
        while (row < end) {
          const auto worst = heap.front();
          const auto cutoff = Columns(batches_[worst.batch]);
          while (row < end && !Before(columns, row, cutoff, worst.row, false)) ++row;
          if (row < end) replace();
        }
      }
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
      if (field.type.has_byte_offsets()) {
        std::pmr::vector<StringColumnView> views(resource_.get());
        if (batches_.size() <= count) {
          views.reserve(batches_.size());
          for (const auto& batch : batches_) views.emplace_back(Columns(batch)[c]);
        }
        columns.push_back(MakeStrings(budget_, count, [&](size_t i) {
          const auto& row = order_.rows[position_ + i];
          return views.empty() ? StringAt(Columns(batches_[row.batch])[c], row.row)
                               : views[row.batch].Get(row.row);
        }));
        continue;
      }
      const auto width = ValueBitWidth(field.type) / 8;
      auto values = MutableBuffer::Allocate(budget_, field.type == Type::Boolean ?
          (count + 7) / 8 : CheckedSize(count, width));
      auto* out = values.data();
      std::memset(out, 0, values.size());
      MutableBuffer validity;
      if (field.nullable) {
        validity = MutableBuffer::Allocate(budget_, (count + 7) / 8);
        std::memset(validity.data(), 0, validity.size());
      }
      auto* valid = validity.data();
      for (std::size_t i = 0; i < count; ++i) {
        const auto& row = order_.rows[position_ + i];
        const auto& source = Columns(batches_[row.batch])[c];
        if (!Valid(source, row.row)) continue;
        if (valid) valid[i / 8] |= std::byte(1 << (i % 8));
        if (field.type == Type::Boolean) {
          if (Value(field.type, source, row.row)) out[i / 8] |= std::byte(1 << (i % 8));
        } else if (field.type.id() == TypeId::Decimal128 && source.value_width) {
          const auto value = Value(field.type, source, row.row);
          std::memcpy(out + i * 16, &value, 16);
        } else {
          std::memcpy(out + i * width, source.values.data() + (source.offset + row.row) * width, width);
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
  std::optional<SortRanks> ranks_;
  std::pmr::vector<uint64_t> batch_numbers_;
  std::pmr::vector<Batch> buffered_;
  size_t buffered_index_ = 0;
  bool heap_ = false;
  std::optional<Batch> pending_;
  uint64_t batch_number_ = 0, next_row_ = 0;
  std::shared_ptr<BudgetResource> collected_resource_;
  std::pmr::vector<Batch> collected_;
  std::size_t position_ = 0, heap_size_ = 0;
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
