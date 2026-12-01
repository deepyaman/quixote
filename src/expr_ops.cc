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

// For four to eight bytes two (possibly overlapping) loads cover the value.
uint64_t ShortWord(std::string_view text) {
  uint32_t head, tail;
  std::memcpy(&head, text.data(), 4);
  std::memcpy(&tail, text.data() + text.size() - 4, 4);
  return (uint64_t(head) << 32) | tail;
}

struct ShortStringSet {
  std::array<uint64_t, 4> words{};
  std::array<unsigned, 4> lengths{};

  explicit ShortStringSet(const BoundExpr& expr) {
    if (expr.op != Op::IsIn || !expr.left->type.has_byte_offsets()) return;
    const auto& strings = expr.membership->strings;
    if (strings.size() > words.size() || !std::ranges::all_of(strings, [](const auto& s) {
          return s.size() >= 4 && s.size() <= 8;
        })) return;
    for (size_t i = 0; i < strings.size(); ++i) {
      words[i] = ShortWord(strings[i]);
      lengths[i] = strings[i].size();
    }
  }

  bool Contains(std::string_view text) const {
    if (text.size() < 4 || text.size() > 8) return false;
    const auto word = ShortWord(text);
    for (size_t i = 0; i < words.size(); ++i)
      if (lengths[i] == text.size() && words[i] == word) return true;
    return false;
  }
};

// March-based Gregorian eras have 146097 days. Use wide day arithmetic
// because Date32 extends beyond std::chrono::year's representable range.
struct CivilDate { int64_t year, month, day; };

CivilDate GregorianDate(int64_t days) {
  const auto z = days + 719468;
  const auto era = (z >= 0 ? z : z - 146096) / 146097;
  const auto day = z - era * 146097;
  const auto year = (day - day / 1460 + day / 36524 - day / 146096) / 365;
  const auto ordinal = day - (365 * year + year / 4 - year / 100);
  const auto march_month = (5 * ordinal + 2) / 153;
  return {era * 400 + year + (ordinal >= 306),
          march_month + (march_month < 10 ? 3 : -9),
          ordinal - (153 * march_month + 2) / 5 + 1};
}
}

Vector EvaluateExprOp(const BoundExpr& expr, const Vector& left, const Vector& right,
                      const Vector& other, uint64_t count, Selection selection, KernelScratch::Slot& out) {
  const bool decimal = expr.type.id() == TypeId::Decimal128;
  const bool string = expr.type.has_byte_offsets();
  Vector result;
  if (string) {
    // Skipped lanes must not retain views into a previous batch.
    out.strings.assign(count, std::string_view{});
    result.strings = out.strings.data();
    if (OwnsStringBytes(expr.op)) {
      out.owned_strings.clear();
      out.owned_strings.resize(selection ? selection->size() : count);
    }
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
  if (expr.op == Op::TypedNull) return result;
  if (decimal || expr.op == Op::DateAddDays || left.errors || right.errors || other.errors)
    out.errors.assign((count + 7) / 8, 0);
  // Borrow physical string buffers once. Arrow inputs can have unaligned
  // offsets and sliced validity. Call this only after checking the lane.
  const auto* offsets = left.string_column ? left.string_column->offsets.data() : nullptr;
  const auto* bytes = left.string_column ? left.string_column->values.data() : nullptr;
  auto text_at = [&](size_t row) -> std::string_view {
    if (!offsets) return *ReadString(left, row);
    int32_t bounds[2];
    std::memcpy(bounds, offsets + (left.offset + row) * sizeof(int32_t), sizeof(bounds));
    if (bounds[0] == bounds[1]) return {};
    return {reinterpret_cast<const char*>(bytes) + bounds[0], size_t(bounds[1] - bounds[0])};
  };
  const ShortStringSet short_set(expr);
  const auto search = NativeByteSearch();
  const auto literals = expr.op == Op::Like ? LikeLiterals::Parse(expr.text) : LikeLiterals{};
  const auto literal_search = literals.first.empty() ? nullptr : NativeLiteralSearch();
  for (size_t j = 0; j < (selection ? selection->size() : count); ++j) {
    const auto row = selection ? (*selection)[j] : j;
    bool valid = Valid(left, row);
    bool failed = Failed(left, row);
    if (expr.right && expr.op != Op::IfElse && expr.op != Op::Coalesce) {
      valid = valid && Valid(right, row);
      failed = valid && (failed || Failed(right, row));
    }
    if (expr.op == Op::IsIn && expr.right) {
      auto mask = [&](const Vector& v, Type type) -> int64_t {
        if (type == Type::Int64) return static_cast<int64_t>(ReadLane(v, row));
        return !Valid(v, row) ? 4 : ReadLane(v, row) ? 2 : 1;
      };
      if (expr.type == Type::Int64) {
        valid = true;
        failed = Failed(left, row) || Failed(right, row);
        if (!failed) out.values[row] = mask(left, expr.left->type) | mask(right, expr.right->type);
      } else if (valid && !failed) {
        auto candidates = mask(right, expr.right->type);
        bool match = candidates & mask(left, Type::Boolean);
        out.values[row] = match;
        valid = match || !(candidates & 4);
      }
    } else if (expr.op == Op::Coalesce || expr.op == Op::IfElse) {
      const bool coalesce = expr.op == Op::Coalesce;
      const bool first = coalesce ? valid : (!failed && valid && ReadLane(left, row));
      const auto& arm = coalesce ? (first ? left : right) : (first ? right : other);
      failed |= Failed(arm, row);
      valid = Valid(arm, row);
      if (valid && !failed) {
        if (string) out.strings[row] = *ReadString(arm, row);
        else if (decimal) {
          const auto input_type = coalesce ? expr.type : (first ? expr.right->type : expr.otherwise->type);
          const auto value = ReadLane(arm, row);
          if (value == 0 || input_type.scale() == expr.type.scale()) out.decimals[row] = value;
          else failed = !ConvertNumeric(value, input_type, expr.type, out.decimals[row]);
        } else out.values[row] = static_cast<int64_t>(ReadLane(arm, row));
      }
    } else if (valid && !failed) {
      switch (expr.op) {
        case Op::Year: case Op::Month: case Op::Day: {
          int64_t days = ReadLane(left, row);
          if (expr.left->type.id() == TypeId::Timestamp) {
            constexpr int64_t day = 86400000000LL;
            days = days / day - (days % day < 0);
          }
          auto date = GregorianDate(days);
          out.values[row] = expr.op == Op::Year ? date.year : expr.op == Op::Month ? date.month : date.day;
          break;
        }
        case Op::DateAddDays: {
          // ReadLane widens both inputs to Int128 before addition.
          const auto days = ReadLane(left, row) + ReadLane(right, row);
          failed = days < INT32_MIN || days > INT32_MAX;
          if (!failed) out.values[row] = static_cast<int64_t>(days);
          break;
        }
        case Op::DateDiffDays: out.values[row] = ReadLane(left, row) - ReadLane(right, row); break;
        case Op::Length:
          out.values[row] = std::ranges::count_if(text_at(row), [](unsigned char c) {
            return (c & 0xc0) != 0x80;
          });
          break;
        case Op::ByteLength: out.values[row] = text_at(row).size(); break;
        case Op::Trim: case Op::LTrim: case Op::RTrim:
          out.strings[row] = TrimSpaces(text_at(row), expr.op != Op::RTrim, expr.op != Op::LTrim);
          break;
        case Op::Concat: {
          const auto prefix = text_at(row);
          const auto suffix = *ReadString(right, row);
          if (prefix.size() > INT32_MAX || suffix.size() > INT32_MAX - prefix.size())
            throw EngineError(ErrorCode::ResourceLimit, "UTF-8 data exceeds 32-bit offsets");
          auto& value = out.owned_strings[j];
          value.reserve(prefix.size() + suffix.size());
          value.assign(prefix);
          value.append(suffix);
          out.strings[row] = value;
          break;
        }
        case Op::Lower: case Op::Upper: {
          auto& value = out.owned_strings[j];
          value.assign(text_at(row));
          if (expr.op == Op::Lower) {
            for (auto& c : value) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
          } else {
            for (auto& c : value) if (c >= 'a' && c <= 'z') c -= 'a' - 'A';
          }
          out.strings[row] = value;
          break;
        }
        case Op::IsIn: {
          const auto& list = *expr.membership;
          bool match;
          if (expr.left->type.has_byte_offsets()) {
            const auto text = text_at(row);
            match = short_set.lengths[0] ? short_set.Contains(text)
                                         : std::ranges::binary_search(list.strings, text);
          } else {
            match = std::ranges::binary_search(list.integers, static_cast<int64_t>(ReadLane(left, row)));
          }
          out.values[row] = match;
          valid = match || !list.has_null;
          break;
        }
        case Op::StartsWith: out.values[row] = text_at(row).starts_with(expr.text); break;
        case Op::EndsWith: out.values[row] = text_at(row).ends_with(expr.text); break;
        case Op::Contains: out.values[row] = ContainsString(text_at(row), expr.text, search); break;
        case Op::Like: {
          const auto text = text_at(row);
          out.values[row] = literal_search ? literals.Matches(text, literal_search)
                                           : LikeString(text, expr.text, search);
          break;
        }
        case Op::Substr: out.strings[row] = Substring(text_at(row), expr.value, expr.length); break;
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
