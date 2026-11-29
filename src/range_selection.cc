// SPDX-License-Identifier: Apache-2.0
#include "range_selection.h"

namespace quixote::detail {
namespace {
bool AddComparison(const BoundExpr& expr, std::span<const Column> input, uint64_t begin,
                   FilterRanges& ranges, std::array<size_t, 4>& indices) {
  if (expr.op == Op::And) {
    return AddComparison(*expr.left, input, begin, ranges, indices) &&
           AddComparison(*expr.right, input, begin, ranges, indices);
  }
  if (expr.op != Op::Less && expr.op != Op::LessEqual && expr.op != Op::Equal) return false;
  const bool reversed = expr.right->op == Op::Column;
  const auto& column = reversed ? *expr.right : *expr.left;
  const auto& operand = reversed ? *expr.left : *expr.right;
  // Integer literals enter both public APIs as Int64. An explicit Int32 cast
  // is exact when its literal fits the physical lane, checked below.
  const bool int32_cast = operand.op == Op::Cast && operand.type == Type::Int32 &&
                          operand.left->type == Type::Int64;
  const auto& literal = int32_cast ? *operand.left : operand;
  if (column.op != Op::Column || literal.op != Op::Literal) return false;
  const auto& data = input[column.column];
  unsigned width;
  Int128 bound;
  if (UsesInt32Lanes(column.type, data)) {
    width = 4;
    bound = literal.value;
  } else if (column.type.id() == TypeId::Decimal128 && data.value_width) {
    width = data.value_width;
    bound = literal.decimal;
    int delta = column.type.scale() - literal.type.scale();
    if (delta < 0 || __builtin_mul_overflow(bound, DecimalPower(delta), &bound)) return false;
  } else return false;
  const Int128 min = width == 4 ? INT32_MIN : INT64_MIN;
  const Int128 max = width == 4 ? INT32_MAX : INT64_MAX;
  // Leave out-of-range literals to the expression evaluator, including cast errors.
  if (bound < min || bound > max) return false;
  Int128 lo = min, hi = max;
  if (expr.op == Op::Equal) lo = hi = bound;
  else if (reversed) lo = bound + (expr.op == Op::Less);
  else hi = bound - (expr.op == Op::Less);
  if (lo > hi) { lo = 1; hi = 0; }
  size_t i = 0;
  while (i < ranges.size && indices[i] != column.column) ++i;
  if (i == ranges.size) {
    if (i == indices.size()) return false;
    indices[i] = column.column;
    auto offset = begin + data.offset;
    ranges.columns[i] = {data.values.data() + offset * width,
        data.validity.size() ? reinterpret_cast<const uint8_t*>(data.validity.data()) : nullptr,
        offset, width, static_cast<int64_t>(min), static_cast<int64_t>(max)};
    ++ranges.size;
  }
  auto& range = ranges.columns[i];
  range.lower = std::max(range.lower, static_cast<int64_t>(lo));
  range.upper = std::min(range.upper, static_cast<int64_t>(hi));
  return true;
}
}

FilterRanges BindRanges(const BoundPlan& plan, std::span<const Column> input, uint64_t begin) {
  FilterRanges ranges;
  std::array<size_t, 4> indices{};
  for (const auto& expr : plan.predicates) {
    // An AND with an unsupported sibling must still evaluate the entire
    // expression, including any arithmetic errors, on its original input.
    if (expr->op == Op::And) {
      auto trial = ranges;
      if (!AddComparison(*expr, input, begin, trial, indices)) break;
      ranges = trial;
    } else if (!AddComparison(*expr, input, begin, ranges, indices)) break;
    ++ranges.predicates;
  }
  return ranges;
}
}
