// SPDX-License-Identifier: Apache-2.0
#include "kernels_ext.h"
#include "string_ops.h"
#include "vendor/arrow/bit_util.h"
#include <algorithm>

namespace quixote::detail {
namespace {
bool Valid(const Vector& v, size_t row) {
  return !v.validity || bits::GetBit(v.validity, v.offset + row);
}
bool Failed(const Vector& v, size_t row) {
  return v.errors && bits::GetBit(v.errors, row);
}

// March-based Gregorian eras have 146097 days. Use wide day arithmetic
// because Date32 extends beyond std::chrono::year's representable range.
int64_t CivilYear(int64_t days) {
  const auto z = days + 719468;
  const auto era = (z >= 0 ? z : z - 146096) / 146097;
  const auto day = z - era * 146097;
  const auto year = (day - day / 1460 + day / 36524 - day / 146096) / 365;
  const auto ordinal = day - (365 * year + year / 4 - year / 100);
  return era * 400 + year + (ordinal >= 306);
}
}

Vector EvaluateExprOp(const BoundExpr& expr, const Vector& left, const Vector& right,
                      const Vector& other, uint64_t count, Selection selection, KernelScratch::Slot& out) {
  const bool decimal = expr.type.id() == TypeId::Decimal128;
  const bool string = expr.type == Type::Utf8;
  Vector result;
  if (string) {
    // Skipped lanes must not retain views into a previous batch.
    out.strings.assign(count, std::string_view{});
    result.strings = out.strings.data();
  } else if (decimal) {
    out.decimals.resize(count);
    result.kind = Vector::Decimal128;
    result.values = reinterpret_cast<const std::byte*>(out.decimals.data());
  } else {
    out.values.resize(count);
    result.kind = Vector::Integers;
    result.values = reinterpret_cast<const std::byte*>(out.values.data());
  }
  if (expr.nullable) {
    out.validity.assign((count + 7) / 8, 0);
    result.validity = out.validity.data();
  }
  if (decimal || left.errors || right.errors || other.errors) out.errors.assign((count + 7) / 8, 0);
  const auto search = NativeByteSearch();
  for (size_t j = 0; j < (selection ? selection->size() : count); ++j) {
    const auto row = selection ? (*selection)[j] : j;
    bool valid = Valid(left, row);
    bool failed = Failed(left, row);
    if (expr.op == Op::IfElse) {
      const bool then_arm = !failed && valid && ReadLane(left, row);
      const auto& arm = then_arm ? right : other;
      failed |= Failed(arm, row);
      valid = Valid(arm, row);
      if (valid && !failed) {
        if (string) out.strings[row] = *ReadString(arm, row);
        else if (decimal) {
          const auto input_type = then_arm ? expr.right->type : expr.otherwise->type;
          const auto value = ReadLane(arm, row);
          if (input_type.scale() == expr.type.scale()) out.decimals[row] = value;
          else failed = !ConvertNumeric(value, input_type, expr.type, out.decimals[row]);
        } else out.values[row] = static_cast<int64_t>(ReadLane(arm, row));
      }
    } else if (valid && !failed) {
      switch (expr.op) {
        case Op::Year: out.values[row] = CivilYear(static_cast<int64_t>(ReadLane(left, row))); break;
        case Op::IsIn: {
          const auto& list = *expr.membership;
          const bool match = expr.left->type == Type::Utf8
              ? std::ranges::binary_search(list.strings, *ReadString(left, row))
              : std::ranges::binary_search(list.integers, static_cast<int64_t>(ReadLane(left, row)));
          out.values[row] = match;
          valid = match || !list.has_null;
          break;
        }
        case Op::StartsWith: out.values[row] = ReadString(left, row)->starts_with(expr.text); break;
        case Op::EndsWith: out.values[row] = ReadString(left, row)->ends_with(expr.text); break;
        case Op::Contains: out.values[row] = ContainsString(*ReadString(left, row), expr.text, search); break;
        case Op::Like: out.values[row] = LikeString(*ReadString(left, row), expr.text, search); break;
        case Op::Substr: out.strings[row] = Substring(*ReadString(left, row), expr.value, expr.length); break;
        default: throw EngineError(ErrorCode::Internal, "unexpected scalar operation");
      }
    }
    if (failed) {
      bits::SetBitTo(out.errors.data(), row, true);
      result.errors = out.errors.data();
    }
    if (result.validity) bits::SetBitTo(out.validity.data(), row, valid || failed);
  }
  return result;
}
}
