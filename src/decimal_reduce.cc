// SPDX-License-Identifier: Apache-2.0
#include "decimal_reduce.h"
#include "quixote/error.h"
#include <bit>
#include <cstring>

namespace quixote::detail {
std::optional<DecimalProduct> BindDecimalProduct(const BoundPlan& plan) {
  if (!plan.keys.empty() || plan.predicates.empty() || plan.values.size() != 1) return {};
  const auto& sum = *plan.values.front();
  if (sum.op != Op::Sum || sum.type.id() != TypeId::Decimal128) return {};
  const auto& product = *sum.left;
  if (product.op != Op::Multiply || product.left->op != Op::Column) return {};
  const auto& factor = *product.right;
  if (factor.op == Op::Column)
    return DecimalProduct{product.left->column, factor.column, product.type, factor.type, {}};
  if (factor.op != Op::Subtract || factor.left->op != Op::Literal || factor.right->op != Op::Column ||
      factor.type.scale() != factor.right->type.scale()) return {};
  Int128 constant;
  if (__builtin_mul_overflow(factor.left->decimal,
      DecimalPower(factor.type.scale() - factor.left->type.scale()), &constant)) return {};
  return DecimalProduct{product.left->column, factor.right->column, product.type, factor.type, constant};
}

void DecimalProduct::Accumulate(const FilterRanges& ranges, const Column& a, const Column& b,
                                uint64_t begin, uint64_t count, DecimalSum& sum, Accumulator& state) const {
  const bool subtract = subtract_from.has_value();
  const Int128 constant = subtract_from.value_or(0);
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
      product_type.precision() >= 19 && (!subtract ||
      (factor_type.precision() >= 10 && constant >= INT32_MIN && constant <= INT32_MAX));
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
      if (subtract && (__builtin_sub_overflow(constant, right, &right) || !FitsDecimal(right, factor_type)))
        throw EngineError(ErrorCode::Invalid, "decimal arithmetic overflow");
      Int128 result;
      if (!MultiplyDecimal(load(a, a.offset + i), right, product_type, result))
        throw EngineError(ErrorCode::Invalid, "decimal arithmetic overflow");
      sum.Add(result);
      ++valid;
    }
  }
  if (valid > UINT64_MAX - state.count) throw EngineError(ErrorCode::Invalid, "decimal sum row count overflow");
  state.count += valid;
}
}
