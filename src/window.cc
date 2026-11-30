// SPDX-License-Identifier: Apache-2.0
#include "window.h"

#include "kernels_ext.h"
#include "vendor/arrow/bit_util.h"

namespace quixote {
Expr RowNumber() { return detail::ExprAccess::Make({detail::Op::RowNumber}); }
Expr Rank() { return detail::ExprAccess::Make({detail::Op::Rank}); }
Expr DenseRank() { return detail::ExprAccess::Make({detail::Op::DenseRank}); }
Expr Expr::Lag(int64_t offset, std::optional<Expr> fallback) const {
  return detail::ExprAccess::Make({detail::Op::Lag, {}, offset, Type::Int64, node_,
                                   fallback ? fallback->node_ : nullptr});
}
Expr Expr::Lead(int64_t offset, std::optional<Expr> fallback) const {
  return detail::ExprAccess::Make({detail::Op::Lead, {}, offset, Type::Int64, node_,
                                   fallback ? fallback->node_ : nullptr});
}
}  // namespace quixote

namespace quixote::detail {
namespace {
// String views borrow a retained input batch or a bound literal.
struct Cell {
  Int128 value = 0;
  std::string_view text{};
  bool valid = true;
};

Cell Read(Type type, const Column& col, size_t row) {
  const auto v = ColumnVector(type, col);
  if (v.validity && !bits::GetBit(v.validity, v.offset + row)) return {.valid = false};
  if (type == Type::Utf8) return {.text = *StringAt(col, row)};
  return {ReadLane(v, row)};
}

int Compare(Type type, Cell a, Cell b) {
  if (!a.valid || !b.valid) return int(a.valid) - int(b.valid);
  if (type == Type::Utf8) return a.text.compare(b.text);
  if (type == Type::Float64)
    return FloatCompare(std::bit_cast<double>(static_cast<int64_t>(a.value)),
                        std::bit_cast<double>(static_cast<int64_t>(b.value)));
  return (a.value > b.value) - (a.value < b.value);
}

Column Pack(const std::shared_ptr<QueryBudget>& budget, Type type, std::span<const Cell> cells) {
  if (type == Type::Utf8)
    return MakeStrings(budget, cells.size(), [&](size_t i) -> StringValue {
      return cells[i].valid ? StringValue(cells[i].text) : std::nullopt;
    });
  const size_t bytes = (cells.size() + 7) / 8;
  const size_t width = ValueBitWidth(type) / 8;
  auto values = MutableBuffer::Allocate(budget, width ? cells.size() * width : bytes);
  if (!width) std::memset(values.data(), 0, bytes);
  MutableBuffer validity;
  for (size_t i = 0; i < cells.size(); ++i) {
    const auto& cell = cells[i];
    if (!cell.valid) {
      if (!validity.size()) {
        validity = MutableBuffer::Allocate(budget, bytes);
        std::memset(validity.data(), 0xff, bytes);
      }
      validity.data()[i / 8] &= ~std::byte(1 << (i % 8));
    }
    auto store = [&](auto v) { std::memcpy(values.data() + i * width, &v, sizeof(v)); };
    if (width == 16) store(cell.value);
    else if (width == 8) store(static_cast<int64_t>(cell.value));
    else if (width == 4) store(static_cast<int32_t>(cell.value));
    else if (cell.value) values.data()[i / 8] |= std::byte(1 << (i % 8));
  }
  return {std::move(values).Freeze(), std::move(validity).Freeze()};
}

struct AggregateState {
  size_t partition = SIZE_MAX, consumed = 0;
  Accumulator acc{};
  DecimalSum wide{};
  Cell extremum{.valid = false};
};

class WindowState {
 public:
  WindowState(std::shared_ptr<BudgetResource> resource, std::shared_ptr<QueryBudget> budget,
              const Input& input, const BoundPlan& plan)
      : resource_(std::move(resource)), budget_(std::move(budget)), input_(input), plan_(plan),
        spec_(*plan.window), batches_(resource_.get()), starts_(resource_.get()),
        peers_(resource_.get()), partitions_(resource_.get()),
        aggregates_(spec_.functions.size(), resource_.get()), cells_(resource_.get()) {}

  InvokeResult Invoke(QueryState& query, OutputState& output) {
    if (output.stopped) return InvokeResult::Finished;
    if (!sealed_) {
      std::optional<Batch> batch;
      bool eof;
      {
        auto& channel = *input_.channel;
        std::lock_guard lock(channel.mutex);
        batch.swap(channel.batch);
        eof = channel.finished;
      }
      if (batch) {
        if (batch->num_rows()) Append(query, std::move(*batch));
        query.Wake();
        return InvokeResult::Ready;
      }
      if (!eof) return InvokeResult::Waiting;
      sealed_ = true;
      partitions_.push_back(peers_.size());
      peers_.push_back(rows_);
    }
    {
      std::lock_guard lock(output.mutex);
      if (output.failed) return InvokeResult::Cancelled;
      if (output.batch) return InvokeResult::OutputBlocked;
      if (position_ == rows_) {
        output.finished = true;
        output.Notify();
      }
    }
    if (position_ == rows_) {
      query.Wake();
      return InvokeResult::Finished;
    }
    auto batch = Emit(query);
    std::lock_guard lock(output.mutex);
    if (output.failed) return InvokeResult::Cancelled;
    output.batch.emplace(std::move(batch));
    output.Notify();
    return InvokeResult::Ready;
  }

 private:
  static void CheckCancelled(QueryState& query) {
    if (query.IsTerminal()) throw EngineError(ErrorCode::Cancelled, "window cancelled");
  }

  // All indexes use sorted row ordinals. A partition starts at a peer boundary.
  void Append(QueryState& query, Batch batch) {
    const size_t index = batches_.size();
    starts_.push_back(rows_);
    batches_.push_back(OwnSharedBuffers(budget_, resource_.get(), std::move(batch)));
    const auto& current = batches_.back();
    const auto columns = Columns(current);
    for (size_t row = 0; row < current.num_rows(); ++row) {
      if (row % quantum == 0) CheckCancelled(query);
      bool partition = rows_ == 0, peer = partition;
      if (!peer) {
        const auto& previous = row ? current : batches_[index - 1];
        const auto previous_row = row ? row - 1 : previous.num_rows() - 1;
        for (size_t k = 0; k < spec_.keys.size(); ++k) {
          const auto c = spec_.keys[k].column;
          auto type = input_.schema.fields[c].type;
          if (Compare(type, Read(type, Columns(previous)[c], previous_row), Read(type, columns[c], row))) {
            partition = k < spec_.partition_keys;
            peer = true;
            break;
          }
        }
      }
      if (partition) partitions_.push_back(peers_.size());
      if (peer) peers_.push_back(rows_);
      ++rows_;
    }
  }

  size_t BatchIndex(size_t row) const {
    return size_t(std::upper_bound(starts_.begin(), starts_.end(), row) - starts_.begin() - 1);
  }

  Cell Navigation(const WindowFunction& fn, Type type, size_t row, size_t start, size_t end) const {
    const bool lag = fn.op == Op::Lag;
    if (fn.offset > (lag ? row - start : end - 1 - row)) {
      if (!fn.fallback) return {.valid = false};
      const auto& v = *fn.fallback;
      return {type.id() == TypeId::Decimal128 ? v.decimal : v.value, v.text};
    }
    const size_t target = lag ? row - fn.offset : row + fn.offset;
    const auto b = BatchIndex(target);
    return Read(type, Columns(batches_[b])[fn.column], target - starts_[b]);
  }

  Cell Aggregate(QueryState& query, const WindowFunction& fn, Type output,
                 AggregateState& state, size_t start, size_t end) {
    if (state.partition != start) {
      state = {};
      state.partition = state.consumed = start;
    }
    const Type type = input_.schema.fields[fn.column].type;
    while (state.consumed < end) {
      CheckCancelled(query);
      const size_t b = BatchIndex(state.consumed);
      const auto& batch = batches_[b];
      const auto& col = Columns(batch)[fn.column];
      const auto local = state.consumed - starts_[b];
      const auto count = std::min({quantum, end - state.consumed, size_t(batch.num_rows() - local)});
      const auto view = ColumnVector(type, col);
      for (size_t i = local; i < local + count; ++i) {
        if (view.validity && !bits::GetBit(view.validity, view.offset + i)) continue;
        if (fn.op == Op::Min || fn.op == Op::Max) {
          const auto cell = Read(type, col, i);
          int cmp = Compare(type, cell, state.extremum);
          if (!state.extremum.valid || (fn.op == Op::Min ? cmp < 0 : cmp > 0)) state.extremum = cell;
        } else if (fn.op != Op::Count) {
          auto value = ReadLane(view, i);
          if (type == Type::Float64) {
            const double sum = std::bit_cast<double>(state.acc.sum) +
                               std::bit_cast<double>(static_cast<int64_t>(value));
            state.acc.sum = std::bit_cast<uint64_t>(sum);
          } else state.wide.Add(value);
        }
        ++state.acc.count;
      }
      state.consumed += count;
    }
    if (fn.op == Op::Count) return {state.acc.count};
    if (fn.op == Op::Min || fn.op == Op::Max) return state.extremum;
    if (!state.acc.count) return {.valid = false};
    if (fn.op == Op::Avg || type == Type::Float64)
      return {FinishExtended(*fn.aggregate, state.acc, &state.wide)};
    Int128 sum;
    if (!state.wide.Get(output, sum)) throw EngineError(ErrorCode::Invalid, "window sum overflow");
    return {sum};
  }

  Batch Emit(QueryState& query) {
    const size_t b = BatchIndex(position_);
    const auto& batch = batches_[b];
    const auto offset = position_ - starts_[b];
    const auto count = std::min(quantum, size_t(batch.num_rows() - offset));
    const size_t original = plan_.schema.fields.size() - spec_.functions.size();
    auto source = Columns(batch).first(original);
    std::pmr::vector<Column> columns(source.begin(), source.end(), resource_.get());
    for (auto& col : columns) col.offset += offset;
    cells_.resize(count);
    for (size_t f = 0; f < spec_.functions.size(); ++f) {
      CheckCancelled(query);
      const auto& fn = spec_.functions[f];
      const auto type = plan_.schema.fields[original + f].type;
      size_t peer = peer_, partition = partition_;
      for (size_t i = 0; i < count; ++i) {
        size_t row = position_ + i;
        if (row == peers_[peer + 1]) ++peer;
        if (peer == partitions_[partition + 1]) ++partition;
        const size_t start = peers_[partitions_[partition]], end = peers_[peer + 1];
        switch (fn.op) {
          case Op::RowNumber: cells_[i] = {row - start + 1}; break;
          case Op::Rank: cells_[i] = {peers_[peer] - start + 1}; break;
          case Op::DenseRank: cells_[i] = {peer - partitions_[partition] + 1}; break;
          case Op::CountRows: cells_[i] = {end - start}; break;
          case Op::Lag: case Op::Lead:
            cells_[i] = Navigation(fn, type, row, start, peers_[partitions_[partition + 1]]);
            break;
          default: {
            const auto value = Aggregate(query, fn, type, aggregates_[f], start, end);
            const auto same_frame = std::min(count - i, end - row);
            std::fill_n(cells_.begin() + i, same_frame, value);
            i += same_frame - 1;
          }
        }
      }
      columns.push_back(Pack(budget_, type, cells_));
      if (f + 1 == spec_.functions.size()) {
        peer_ = peer;
        partition_ = partition;
      }
    }
    position_ += count;
    return MakeSinkBatch(budget_, plan_.schema, count, columns);
  }

  static constexpr size_t quantum = 4096;
  std::shared_ptr<BudgetResource> resource_;
  std::shared_ptr<QueryBudget> budget_;
  const Input& input_;
  const BoundPlan& plan_;
  const WindowPlan& spec_;
  std::pmr::vector<Batch> batches_;
  std::pmr::vector<size_t> starts_, peers_, partitions_;
  std::pmr::vector<AggregateState> aggregates_;
  std::pmr::vector<Cell> cells_;
  size_t rows_ = 0, position_ = 0, peer_ = 0, partition_ = 0;
  bool sealed_ = false;
};
}  // namespace

Invocation MakeWindowPipeline(std::shared_ptr<Input> input, std::shared_ptr<const BoundPlan> plan,
                              std::shared_ptr<OutputState> output) {
  return [input = std::move(input), plan = std::move(plan), output = std::move(output),
          state = std::shared_ptr<WindowState>{}](QueryState& query, size_t index) mutable {
    if (index) return InvokeResult::Waiting;
    if (query.IsTerminal()) return InvokeResult::Cancelled;
    if (!state) {
      auto resource = std::make_shared<BudgetResource>(query.budget());
      state = std::allocate_shared<WindowState>(ResourceAllocator<WindowState>(resource),
          resource, query.budget(), *input, *plan);
    }
    const auto result = state->Invoke(query, *output);
    if (result == InvokeResult::Finished) state.reset();
    return result;
  };
}
}  // namespace quixote::detail
