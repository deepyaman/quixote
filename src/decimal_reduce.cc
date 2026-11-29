// SPDX-License-Identifier: Apache-2.0
#include "decimal_reduce.h"
#include "range_selection.h"
#include "quixote/error.h"
#include <bit>
#include <cstring>

namespace quixote::detail {
bool SupportsDecimalProduct(const BoundPlan& plan) {
  if (!plan.keys.empty() || plan.predicates.empty() || plan.values.size() != 1) return false;
  const auto& sum = *plan.values.front();
  if (sum.op != Op::Sum || sum.type.id() != TypeId::Decimal128) return false;
  const auto& product = *sum.left;
  if (product.op != Op::Multiply || product.left->op != Op::Column) return false;
  const auto& rhs = *product.right;
  return rhs.op == Op::Column ||
         (rhs.op == Op::Subtract && rhs.left->op == Op::Literal && rhs.right->op == Op::Column &&
          rhs.type.scale() == rhs.right->type.scale());
}

bool FilterDecimalProduct(const BoundPlan& plan, std::span<const Column> filters,
                          std::span<const Column> output, uint64_t begin, uint64_t count,
                          DecimalSum& sum, Accumulator& state) {
  const auto ranges = BindRanges(plan, filters, begin);
  if (ranges.predicates != plan.predicates.size()) return false;
  const auto& product = *plan.values.front()->left;
  const auto& factor = *product.right;
  const bool subtract = factor.op == Op::Subtract;
  const auto& a = output[product.left->column];
  const auto& b = output[subtract ? factor.right->column : factor.column];
  if (!a.value_width || !b.value_width) return false;
  Int128 constant = 0;
  if (subtract && __builtin_mul_overflow(factor.left->decimal,
      DecimalPower(factor.type.scale() - factor.left->type.scale()), &constant)) return false;
  const auto load = [](const Column& column, uint64_t i) -> Int128 {
    if (column.value_width == 4) {
      int32_t value;
      std::memcpy(&value, column.values.data() + i * 4, 4);
      return value;
    }
    int64_t value;
    std::memcpy(&value, column.values.data() + i * 8, 8);
    return value;
  };
  const auto present = [](const Column& column, uint64_t i) {
    return !column.validity.size() || ((uint8_t(column.validity.data()[i / 8]) >> (i % 8)) & 1);
  };
  const bool narrow = !a.validity.size() && !b.validity.size() &&
      product.type.precision() >= 19 && (!subtract ||
      (factor.type.precision() >= 10 && constant >= INT32_MIN && constant <= INT32_MAX));
  uint64_t valid = 0;
  for (uint64_t row = 0; row < count; row += 64) {
    const auto n = static_cast<unsigned>(std::min<uint64_t>(64, count - row));
    uint64_t mask = RangeMask(ranges.columns[0], row, n);
    for (size_t c = 1; c < ranges.size && mask; ++c) mask &= RangeMask(ranges.columns[c], row, n);
    while (mask) {
      const auto lane = std::countr_zero(mask);
      const auto i = begin + row + lane;
      if (narrow && ((mask >> lane) & 15) == 15) {
        int64_t products[4];
        if (NarrowProducts(a.values.data() + (a.offset + i) * a.value_width, a.value_width,
                           b.values.data() + (b.offset + i) * b.value_width, b.value_width,
                           subtract, static_cast<int32_t>(constant), products)) {
          sum.Add(Int128(products[0]) + products[1] + products[2] + products[3]);
          valid += 4;
          mask &= ~(uint64_t{15} << lane);
          continue;
        }
      }
      mask &= mask - 1;
      if (!present(a, a.offset + i) || !present(b, b.offset + i)) continue;
      auto right = load(b, b.offset + i);
      if (subtract && (__builtin_sub_overflow(constant, right, &right) || !FitsDecimal(right, factor.type)))
        throw EngineError(ErrorCode::Invalid, "decimal arithmetic overflow");
      Int128 result;
      if (!MultiplyDecimal(load(a, a.offset + i), right, product.type, result))
        throw EngineError(ErrorCode::Invalid, "decimal arithmetic overflow");
      sum.Add(result);
      ++valid;
    }
  }
  if (valid > UINT64_MAX - state.count) throw EngineError(ErrorCode::Invalid, "decimal sum row count overflow");
  state.count += valid;
  return true;
}
}
