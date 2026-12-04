// SPDX-License-Identifier: MIT
#include "masked_reduce.h"
#include "kernels.h"
#include <cstring>
#include <utility>
#if defined(__aarch64__) && !defined(QUIXOTE_MASKS_PORTABLE)
#include <arm_neon.h>
#endif

namespace quixote::detail {
#if defined(QUIXOTE_HAS_MASKED_REDUCE_AVX2) && !defined(QUIXOTE_MASKS_PORTABLE)
Accumulator FilterSumInt64Avx2(const std::byte*, const std::byte*, const std::byte*,
    uint64_t, int64_t, bool) noexcept;
#endif
namespace {
template <bool Less, bool PredicateIsLeft = false>
Accumulator Reduce(const std::byte* predicate, const std::byte* left,
    const std::byte* right, uint64_t rows, int64_t value) noexcept {
  Accumulator result;
  uint64_t row = 0;
#if defined(__aarch64__) && !defined(QUIXOTE_MASKS_PORTABLE)
  auto sum0 = vdupq_n_u64(0), sum1 = vdupq_n_u64(0);
  auto count0 = vdupq_n_u64(0), count1 = vdupq_n_u64(0);
  const auto scalar = vdupq_n_s64(value);
  for (; rows - row >= 4; row += 4) {
    int64x2_t p0, p1;
    uint64x2_t a0, a1, b0, b1;
    std::memcpy(&p0, predicate + row * 8, 16);
    std::memcpy(&p1, predicate + (row + 2) * 8, 16);
    if constexpr (PredicateIsLeft) {
      a0 = vreinterpretq_u64_s64(p0);
      a1 = vreinterpretq_u64_s64(p1);
    } else {
      std::memcpy(&a0, left + row * 8, 16);
      std::memcpy(&a1, left + (row + 2) * 8, 16);
    }
    std::memcpy(&b0, right + row * 8, 16);
    std::memcpy(&b1, right + (row + 2) * 8, 16);
    const auto mask0 = Less ? vcltq_s64(p0, scalar) : vceqq_s64(p0, scalar);
    const auto mask1 = Less ? vcltq_s64(p1, scalar) : vceqq_s64(p1, scalar);
    sum0 = vaddq_u64(sum0, vandq_u64(mask0, vaddq_u64(a0, b0)));
    sum1 = vaddq_u64(sum1, vandq_u64(mask1, vaddq_u64(a1, b1)));
    count0 = vsubq_u64(count0, mask0);
    count1 = vsubq_u64(count1, mask1);
  }
  result.sum = vaddvq_u64(vaddq_u64(sum0, sum1));
  result.count = vaddvq_u64(vaddq_u64(count0, count1));
#endif
  for (; row < rows; ++row) {
    int64_t p;
    std::memcpy(&p, predicate + row * 8, 8);
    if (Less ? p < value : p == value) {
      uint64_t a, b;
      if constexpr (PredicateIsLeft) a = static_cast<uint64_t>(p);
      else std::memcpy(&a, left + row * 8, 8);
      std::memcpy(&b, right + row * 8, 8);
      result.sum += a + b;
      ++result.count;
    }
  }
  return result;
}
}

Accumulator FilterSumInt64(const std::byte* predicate, const std::byte* left,
    const std::byte* right, uint64_t rows, int64_t value, bool less) noexcept {
#if defined(QUIXOTE_HAS_MASKED_REDUCE_AVX2) && !defined(QUIXOTE_MASKS_PORTABLE)
  if (__builtin_cpu_supports("avx2"))
    return FilterSumInt64Avx2(predicate, left, right, rows, value, less);
#endif
#if defined(__aarch64__) && !defined(QUIXOTE_MASKS_PORTABLE)
  if (predicate == right) std::swap(left, right);
  if (predicate == left)
    return less ? Reduce<true, true>(predicate, left, right, rows, value)
                : Reduce<false, true>(predicate, left, right, rows, value);
#endif
  return less ? Reduce<true>(predicate, left, right, rows, value)
              : Reduce<false>(predicate, left, right, rows, value);
}

bool SupportsMaskedReduction(const BoundPlan& plan) noexcept {
  if (!plan.aggregate || !plan.keys.empty() || plan.values.size() != 1 || plan.predicates.size() != 1)
    return false;
  const auto& predicate = *plan.predicates[0];
  const auto& aggregate = *plan.values[0];
  if (aggregate.op != Op::Sum || aggregate.type != Type::Int64) return false;
  const auto& value = *aggregate.left;
  return (predicate.op == Op::Less || predicate.op == Op::Equal) && !predicate.nullable &&
      predicate.left->op == Op::Column && predicate.left->type == Type::Int64 &&
      predicate.right->op == Op::Literal && predicate.right->type == Type::Int64 &&
      value.op == Op::Add && !value.nullable && value.left->op == Op::Column &&
      value.right->op == Op::Column && value.left->type == Type::Int64 &&
      value.right->type == Type::Int64;
}
}
