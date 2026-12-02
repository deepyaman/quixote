// SPDX-License-Identifier: Apache-2.0
#include "set_ops.h"
#include "kernels_ext.h"
#include <algorithm>
#include <limits>

namespace quixote::detail {
// Both branches use positional names privately, so a user column can have any
// name. Sum the side marker and count all rows in the same spillable hash group.
JoinChild CountSetInputs(const SetPlan& plan, const Schema& schema) {
  auto keys = schema;
  for (size_t i = 0; i < keys.fields.size(); ++i) keys.fields[i].name = std::to_string(i);
  auto tagged = keys;
  tagged.fields.push_back({"left", Type::Int8, false});
  auto tag = [&](const JoinChild& child, bool left) {
    auto projection = std::make_shared<BoundPlan>(BindInput(keys));
    projection->schema = tagged;
    projection->values.push_back(std::make_shared<BoundExpr>(BoundExpr{Op::Literal, Type::Int8, false, 0, left}));
    projection->upstream = child.plan;
    return JoinChild{child.input, std::move(projection)};
  };
  auto both = std::make_shared<SetPlan>(tag(plan.left, true), tag(plan.right, false), SetKind::UnionAll);
  auto counts = BindSelect(BindInput(tagged), {Col("left").Sum(), CountRows()});
  auto groups = std::make_shared<BoundPlan>(BindInput(keys));
  groups->aggregate = true;
  groups->keys.swap(groups->values);
  groups->values = std::move(counts.values);
  groups->schema.fields.insert(groups->schema.fields.end(), counts.schema.fields.begin(), counts.schema.fields.end());
  return {std::make_shared<Input>(std::move(tagged), std::move(both)), std::move(groups)};
}

namespace {
uint64_t Copies(SetKind kind, uint64_t left, uint64_t right) {
  switch (kind) {
    case SetKind::Intersect: return left && right;
    case SetKind::IntersectAll: return std::min(left, right);
    case SetKind::Except: return left && !right;
    case SetKind::ExceptAll: return left - std::min(left, right);
    default: throw EngineError(ErrorCode::Internal, "unexpected set operation");
  }
}
}  // namespace

bool SetRowCursor::Select(const Batch& groups, SetKind kind, uint64_t memory_limit,
                          std::pmr::vector<uint32_t>& rows) {
  rows.clear();
  const auto columns = Columns(groups);
  const auto& fields = groups.schema().fields;
  const auto width = columns.size() - 2;
  const auto left_counts = ColumnVector(Type::Int64, columns[width]);
  const auto totals = ColumnVector(Type::Int64, columns[width + 1]);
  // Bounding the combined size keeps every string and binary column within
  // its signed 32-bit offsets, even when the query budget is much larger.
  const auto byte_limit = std::min<uint64_t>(SetBatchByteTarget(memory_limit), std::numeric_limits<int32_t>::max());
  uint64_t bytes = 0;
  while (row_ < groups.num_rows() && rows.size() < 4096 && bytes < byte_limit) {
    if (!remaining_) {
      const auto total = LoadLane<uint64_t>(totals, row_);
      const auto left = total ? LoadLane<uint64_t>(left_counts, row_) : 0;
      remaining_ = Copies(kind, left, total - left);
    }
    if (remaining_) {
      uint64_t row_bytes = sizeof(uint32_t);
      for (size_t c = 0; c < width; ++c) {
        const auto type = fields[c].type;
        if (type.has_byte_offsets()) {
          auto text = StringAt(columns[c], row_);
          row_bytes += type.offset_width() + (text ? text->size() : 0);
        } else {
          row_bytes += (ValueBitWidth(type) + 7) / 8;
        }
        ++row_bytes; // validity
      }
      const auto fits = (byte_limit - bytes) / row_bytes;
      if (!fits && !rows.empty()) break;
      // A single row may exceed the combined target. Each input value already
      // fits its own column's offsets, so that row can be gathered on its own.
      const auto n = std::min({remaining_, uint64_t(4096 - rows.size()), std::max<uint64_t>(1, fits)});
      rows.insert(rows.end(), n, row_);
      remaining_ -= n;
      bytes += n * row_bytes;
    }
    if (!remaining_) ++row_;
  }
  return row_ == groups.num_rows();
}

Invocation EmitSetRows(SetKind kind, Schema schema, std::shared_ptr<OutputState> groups,
                       std::shared_ptr<OutputState> output) {
  return [kind, schema = std::move(schema), groups, output, batch = std::optional<Batch>{},
          cursor = SetRowCursor{}](QueryState& query, size_t) mutable {
    std::lock_guard publish(output->mutex);
    if (output->stopped || output->finished) return InvokeResult::Finished;
    if (output->batch) return InvokeResult::OutputBlocked;
    if (!batch) {
      std::lock_guard consume(groups->mutex);
      batch.swap(groups->batch);
      if (!batch) {
        if (!groups->finished) return InvokeResult::Waiting;
        output->finished = true;
        output->Notify();
        return InvokeResult::Finished;
      }
      if (output->op) output->op->Input(batch->num_rows());
      cursor = {};
    }

    auto budget = query.budget();
    BudgetResource scratch(budget);
    std::pmr::vector<uint32_t> rows(&scratch);
    const bool finished = cursor.Select(*batch, kind, budget->state()->limit, rows);
    if (!rows.empty()) {
      std::pmr::vector<Column> result(&scratch);
      const auto columns = Columns(*batch);
      const auto width = schema.fields.size();
      result.reserve(width);
      for (size_t c = 0; c < width; ++c)
        result.push_back(GatherColumn(budget, schema.fields[c], columns[c], rows));
      output->CountOutput(rows.size());
      output->batch = MakeBatch(budget, schema, rows.size(), result);
    }
    if (finished) batch.reset();
    output->Notify();
    return InvokeResult::Ready;
  };
}
}  // namespace quixote::detail
