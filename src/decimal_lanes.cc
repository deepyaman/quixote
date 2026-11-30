// SPDX-License-Identifier: Apache-2.0
#include "decimal_lanes.h"
#include "kernels_ext.h"
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace quixote::detail {
namespace {
bool Lanes(const Vector& v, int scale_delta, DecimalLanes& out) {
  if (v.errors || v.validity) return false;
  if (v.kind == Vector::DecimalScalar) {
    Int128 scaled;
    if (__builtin_mul_overflow(v.decimal, DecimalPower(scale_delta), &scaled) ||
        scaled < INT64_MIN || scaled > INT64_MAX) return false;
    out = {nullptr, 0, static_cast<int64_t>(scaled)};
    return true;
  }
  if (scale_delta) return false;
  unsigned width;
  switch (v.kind) {
    case Vector::Decimal32: width = 4; break;
    case Vector::Decimal64: width = 8; break;
    case Vector::Decimal128: width = 16; break;
    default: return false;
  }
  out = {v.values + width * v.offset, width, 0};
  return true;
}

#if defined(__aarch64__)
size_t DecimalLanesNeon(Op op, DecimalLanes a, DecimalLanes b, int64_t min, int64_t max,
                        std::span<int64_t> out) {
  const auto load = [](DecimalLanes v, size_t i, int64x2_t& result) {
    if (!v.width) {
      result = vdupq_n_s64(v.literal);
    } else if (v.width == 4) {
      int32x2_t words;
      std::memcpy(&words, v.data + i * 4, 8);
      result = vmovl_s32(words);
    } else if (v.width == 8) {
      std::memcpy(&result, v.data + i * 8, 16);
    } else {
      int64x2_t x, y;
      std::memcpy(&x, v.data + i * 16, 16);
      std::memcpy(&y, v.data + i * 16 + 16, 16);
      result = vuzp1q_s64(x, y);
      const auto fits = vceqq_s64(vuzp2q_s64(x, y), vshrq_n_s64(result, 63));
      if (vminvq_u32(vreinterpretq_u32_u64(fits)) != UINT32_MAX) return false;
    }
    return true;
  };
  size_t i = 0;
  for (; i + 2 <= out.size(); i += 2) {
    int64x2_t x, y;
    if (!load(a, i, x) || !load(b, i, y)) break;
    int64x2_t value, overflow;
    if (op == Op::Multiply) {
      const auto nx = vmovn_s64(x), ny = vmovn_s64(y);
      const auto fits = vandq_u64(vceqq_s64(x, vmovl_s32(nx)), vceqq_s64(y, vmovl_s32(ny)));
      if (vminvq_u32(vreinterpretq_u32_u64(fits)) != UINT32_MAX) break;
      value = vmull_s32(nx, ny);
      overflow = vdupq_n_s64(0);
    } else {
      const auto different = veorq_s64(x, y);
      value = op == Op::Add ? vaddq_s64(x, y) : vsubq_s64(x, y);
      const auto changed = veorq_s64(x, value);
      overflow = op == Op::Add ? vbicq_s64(changed, different) : vandq_s64(changed, different);
    }
    const auto outside = vorrq_u64(vcltq_s64(value, vdupq_n_s64(min)), vcgtq_s64(value, vdupq_n_s64(max)));
    const auto invalid = vorrq_u64(outside, vcltq_s64(overflow, vdupq_n_s64(0)));
    if (vmaxvq_u32(vreinterpretq_u32_u64(invalid))) break;
    vst1q_s64(out.data() + i, value);
  }
  return i;
}
#endif
}  // namespace

bool TryDecimal64(const BoundExpr& expr, const Vector& left, const Vector& right,
                  size_t count, KernelScratch::Slot& slot) {
  const auto op = expr.op;
  if (op != Op::Add && op != Op::Subtract && op != Op::Multiply) return false;
  DecimalLanes a, b;
  const auto scale = expr.type.scale();
  if (!Lanes(left, op == Op::Multiply ? 0 : scale - expr.left->type.scale(), a) ||
      !Lanes(right, op == Op::Multiply ? 0 : scale - expr.right->type.scale(), b)) return false;
  const bool wide = expr.type.precision() >= 19;
  const int64_t max = wide ? INT64_MAX : static_cast<int64_t>(DecimalPower(expr.type.precision()) - 1);
  const int64_t min = wide ? INT64_MIN : -max;
  slot.values.resize(count);
  size_t i = 0;
#if defined(QUIXOTE_HAS_DECIMAL_AVX2)
  if (__builtin_cpu_supports("avx2")) i = DecimalLanesAvx2(op, a, b, min, max, slot.values);
#elif defined(__aarch64__)
  i = DecimalLanesNeon(op, a, b, min, max, slot.values);
#endif
  for (; i < count; ++i) {
    int64_t x, y;
    if (!a.Get(i, x) || !b.Get(i, y)) return false;
    int64_t result;
    const bool overflow = op == Op::Add ? __builtin_add_overflow(x, y, &result) :
        op == Op::Subtract ? __builtin_sub_overflow(x, y, &result) : __builtin_mul_overflow(x, y, &result);
    if (overflow || result < min || result > max) return false;
    slot.values[i] = result;
  }
  return true;
}
}
