// SPDX-License-Identifier: Apache-2.0
#include "kernels_ext.h"
#include "string_ops.h"
#include "vendor/arrow/bit_util.h"
#include <limits>
#include <charconv>
#include <cstdlib>

namespace quixote::detail {
namespace {
double Number(Int128 v, Type t) {
  if (t.is_floating()) return FloatValue(v, t);
  return static_cast<double>(v) / static_cast<double>(DecimalPower(t.scale()));
}

bool Float32ToDecimal(uint32_t bits, Type to, Int128& result) {
  const auto exponent = (bits >> 23) & 255;
  if (exponent == 255) return false;
  const auto mantissa = (bits & 0x7fffff) + (exponent ? 1u << 23 : 0);
  if (!mantissa) { result = 0; return true; }
  // Scale the exact binary fraction by 5^scale and a power of two. The
  // 24-bit significand times 5^38 fits in 113 bits on both supported hosts.
  UInt128 magnitude = mantissa * static_cast<UInt128>(DecimalPower(to.scale()) >> to.scale());
  int shift = static_cast<int>(exponent ? exponent : 1) - 150 + to.scale();
  const UInt128 limit = DecimalPower(to.precision()) - 1;
  if (shift >= 0) {
    if (shift >= 128 || magnitude > (limit >> shift)) return false;
    magnitude <<= shift;
  } else {
    magnitude = shift <= -128 ? 0 : magnitude >> -shift;
    if (magnitude > limit) return false;
  }
  result = static_cast<Int128>(magnitude);
  if (bits >> 31) result = -result;
  return true;
}
}  // namespace

void GatherStringOffsets(const std::byte* offsets, std::span<const uint32_t> selection, int32_t* ends) {
  ends[0] = 0;
  for (size_t i = 0; i < selection.size(); ++i) {
    int32_t pair[2];
    std::memcpy(pair, offsets + 4 * size_t(selection[i]), 8);
    const auto length = pair[1] - pair[0];
    if (length > std::numeric_limits<int32_t>::max() - ends[i])
      throw EngineError(ErrorCode::ResourceLimit, "UTF-8 data exceeds 32-bit offsets");
    ends[i + 1] = ends[i] + length;
  }
}

Column GatherStrings(const std::shared_ptr<QueryBudget>& budget, const Column& column,
                     std::span<const uint32_t> selection) {
  if (selection.empty() || column.validity.size())
    return MakeStrings(budget, selection.size(), [&](size_t i) { return StringAt(column, selection[i]); });
  const auto* src = column.values.data();
  const auto* offsets = column.offsets.data() + 4 * column.offset;
  auto out_offsets = MutableBuffer::Allocate(budget, CheckedSize(selection.size() + 1, 4));
  auto* ends = reinterpret_cast<int32_t*>(out_offsets.data());
  GatherStringOffsets(offsets, selection, ends);
  auto values = MutableBuffer::Allocate(budget, ends[selection.size()]);
  auto* dest = values.data();
  for (size_t i = 0; i < selection.size(); ++i) {
    int32_t start;
    std::memcpy(&start, offsets + 4 * size_t(selection[i]), 4);
    auto length = ends[i + 1] - ends[i];
    if (length == 1) dest[ends[i]] = src[start];
    else if (length) std::memcpy(dest + ends[i], src + start, length);
  }
  return {std::move(values).Freeze(), {}, 0, 0, std::move(out_offsets).Freeze()};
}

bool ConvertNumeric(Int128 input, Type from, Type to, Int128& result) {
  if (to == Type::Float32) {
    float value;
    if (from.is_floating()) {
      const auto x = FloatValue(input, from);
      value = static_cast<float>(x);
      if (std::isfinite(x) && !std::isfinite(value)) return false;
    } else if (from.scale()) {
      // Parse the exact decimal so a value next to a binary32 midpoint cannot
      // lose the deciding digit in an intermediate binary64 conversion.
      char text[48];
      char* first = text + 39;
      auto magnitude = static_cast<UInt128>(input < 0 ? -input : input);
      do { *--first = '0' + magnitude % 10; magnitude /= 10; } while (magnitude);
      if (input < 0) *--first = '-';
      text[39] = 'e';
      auto end = std::to_chars(text + 40, std::end(text), -from.scale()).ptr;
      *end = '\0';
      value = std::strtof(first, nullptr);  // Integer coefficient and exponent only.
    } else {
      value = static_cast<float>(input);
    }
    result = std::bit_cast<int32_t>(value);
    return true;
  }
  if (to == Type::Boolean) { result = Float32Value(input) != 0.f; return true; }
  if (to == Type::Float64) {
    result = std::bit_cast<int64_t>(Number(input, from));
    return true;
  }
  if (from == Type::Float32 && to.id() == TypeId::Decimal128)
    return Float32ToDecimal(static_cast<uint32_t>(input), to, result);
  if (from.is_floating()) {
    auto v = std::trunc(static_cast<long double>(Number(input, from)) * DecimalPower(to.scale()));
    if (!std::isfinite(v) || v < -std::ldexp(1.L, 127) || v >= std::ldexp(1.L, 127)) return false;
    result = static_cast<Int128>(v);
  } else if (from.scale() > to.scale()) {
    result = input / DecimalPower(from.scale() - to.scale());
  } else if (__builtin_mul_overflow(input, DecimalPower(to.scale() - from.scale()), &result)) {
    return false;
  }
  if (to.id() == TypeId::Decimal128) return FitsDecimal(result, to);
  if (to == Type::Int32) return result >= INT32_MIN && result <= INT32_MAX;
  return result >= INT64_MIN && result <= INT64_MAX;
}

namespace {
bool CompareResult(Op op, int cmp) {
  if (op == Op::Less) return cmp < 0;
  if (op == Op::LessEqual) return cmp <= 0;
  if (op == Op::NotEqual) return cmp != 0;
  return cmp == 0;
}
bool Extreme(const BoundExpr& e, Int128 candidate, Int128 current) {
  const auto cmp = e.type.is_floating()
                       ? FloatCompare(Number(candidate, e.type), Number(current, e.type))
                       : (candidate > current) - (candidate < current);
  return e.op == Op::Min ? cmp < 0 : cmp > 0;
}
Int128 Stored(const BoundExpr& e, const Accumulator& a, const DecimalSum* d) {
  return e.type.id() == TypeId::Decimal128 ? std::bit_cast<Int128>(d->low)
                                           : std::bit_cast<int64_t>(a.sum);
}
void Store(const BoundExpr& e, Int128 v, Accumulator& a, DecimalSum* d) {
  if (e.type.id() == TypeId::Decimal128)
    d->low = v;
  else
    a.sum = static_cast<uint64_t>(v);
}
void UpdateStringExtremum(Op op, std::string_view candidate, Accumulator& state,
                          StringExtrema& extrema) {
  if (!state.count) {
    state.sum = extrema.size();
    extrema.emplace_back(candidate);
    return;
  }
  auto& winner = extrema[state.sum];
  if (op == Op::Min ? candidate < winner : candidate > winner) winner.assign(candidate);
}
void AddDouble(Accumulator& a, double value) {
  a.sum = std::bit_cast<uint64_t>(std::bit_cast<double>(a.sum) + value);
}
}  // namespace
bool ExtendedOp(const BoundExpr& e) {
  return e.op == Op::Cast || e.op == Op::Divide || e.op == Op::Negate ||
         (e.right &&
          (e.left->type.has_byte_offsets() || e.left->type.is_floating() || e.left->type == Type::Int32));
}
void EvaluateExtended(const BoundExpr& e, const Vector& left, const Vector& right, uint64_t count,
                      Selection selected, KernelScratch::Slot& out, uint8_t* validity, uint8_t* errors,
                      bool& failed) {
  auto type = e.left->type;
  for (uint64_t j = 0; j < (selected ? selected->size() : count); ++j) {
    const auto i = selected ? (*selected)[j] : j;
    const bool valid = (!left.validity || bits::GetBit(left.validity, left.offset + i)) &&
                       (!right.validity || bits::GetBit(right.validity, right.offset + i));
    if (validity) bits::SetBitTo(validity, i, valid);
    // Evaluate propagates child errors after combining operand validity.
    if (!valid || (left.errors && bits::GetBit(left.errors, i)) ||
        (right.errors && bits::GetBit(right.errors, i))) continue;
    auto a = ReadLane(left, i), b = ReadLane(right, i);
    Int128 v = 0;
    bool ok = true;
    if (e.op == Op::Cast) {
      ok = ConvertNumeric(a, type, e.type, v);
    } else if (type == Type::Float32) {
      float x = Float32Value(a), y = Float32Value(b);
      if (e.type == Type::Boolean)
        v = CompareResult(e.op, FloatCompare(x, y));
      else
        v = std::bit_cast<int32_t>(e.op == Op::Negate ? -x : e.op == Op::Add ? x + y :
                                   e.op == Op::Subtract ? x - y : e.op == Op::Divide ? x / y : x * y);
    } else if (e.op == Op::Divide) {
      v = std::bit_cast<int64_t>(Number(a, type) / Number(b, e.right->type));
    } else if (type.has_byte_offsets()) {
      v = CompareResult(e.op, ReadString(left, i)->compare(*ReadString(right, i)));
    } else if (type == Type::Float64) {
      double x = Number(a, type), y = Number(b, type);
      if (e.type == Type::Boolean)
        v = CompareResult(e.op, FloatCompare(x, y));
      else
        v = std::bit_cast<int64_t>(e.op == Op::Negate     ? -x
                                   : e.op == Op::Add      ? x + y
                                   : e.op == Op::Subtract ? x - y
                                                          : x * y);
    } else if (type.id() == TypeId::Decimal128) {
      ok = !__builtin_sub_overflow(Int128{0}, a, &v) && FitsDecimal(v, type);
    } else if (e.type == Type::Boolean) {
      v = CompareResult(e.op, (a > b) - (a < b));
    } else {
      const UInt128 x = a, y = b;
      const auto word = e.op == Op::Negate     ? -x
                        : e.op == Op::Add      ? x + y
                        : e.op == Op::Subtract ? x - y
                                               : x * y;
      v = type == Type::Int32 ? static_cast<int32_t>(word) : static_cast<int64_t>(word);
    }
    if (!ok) {
      failed = true;
      bits::SetBitTo(errors, i, true);
    }
    if (e.type.id() == TypeId::Decimal128)
      out.decimals[i] = v;
    else
      out.values[i] = static_cast<int64_t>(v);
  }
}
void AccumulateExtended(const BoundExpr& e, const Vector& v, uint64_t row, Accumulator& a,
                        DecimalSum* wide, StringExtrema& extrema) {
  if (v.validity && !bits::GetBit(v.validity, v.offset + row)) return;
  if (e.type.has_byte_offsets()) {
    UpdateStringExtremum(e.op, *ReadString(v, row), a, extrema);
  } else {
    auto value = ReadLane(v, row);
    if (e.op == Op::Min || e.op == Op::Max) {
      if (!a.count || Extreme(e, value, Stored(e, a, wide))) Store(e, value, a, wide);
    } else if (e.left->type.is_floating())
      AddDouble(a, Number(value, e.left->type));
    else
      wide->Add(value);
  }
  ++a.count;
}
void MergeExtended(const BoundExpr& e, Accumulator& a, DecimalSum* wide, StringExtrema& extrema,
                   const Accumulator& b, const DecimalSum* other, const StringExtrema& source) {
  if (!b.count) return;
  if (e.type.has_byte_offsets()) {
    UpdateStringExtremum(e.op, source[b.sum], a, extrema);
  } else if (e.op == Op::Min || e.op == Op::Max) {
    auto value = Stored(e, b, other);
    if (!a.count || Extreme(e, value, Stored(e, a, wide))) Store(e, value, a, wide);
  } else if (e.left->type.is_floating())
    AddDouble(a, std::bit_cast<double>(b.sum));
  else
    wide->Merge(*other);
  a.count += b.count;
}
Int128 FinishExtended(const BoundExpr& e, const Accumulator& a, const DecimalSum* wide) {
  if (!a.count) return 0;
  if (e.op != Op::Avg) return Stored(e, a, wide);
  double sum = std::bit_cast<double>(a.sum);
  if (!e.left->type.is_floating()) {
    const bool negative = (wide->high >> 127) != 0;
    UInt128 lo = wide->low, hi = wide->high;
    if (negative) {
      lo = -lo;
      hi = ~hi + (lo == 0);
    }
    sum = (negative ? -1. : 1.) * (std::ldexp(static_cast<double>(hi), 128) + static_cast<double>(lo));
    sum /= static_cast<double>(DecimalPower(e.left->type.scale()));
  }
  return std::bit_cast<int64_t>(sum / a.count);
}
}  // namespace quixote::detail
