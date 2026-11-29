// SPDX-License-Identifier: Apache-2.0
#include "kernels.h"
#include "quixote/error.h"
#include "grouping.h"
#if defined(QUIXOTE_HAS_AVX2_SELECTION)
#include "selection_avx2.h"
#endif
#include <bit>
#include <cstring>
#include "batch.h"
#include "kernels_ext.h"
#include "vendor/arrow/bit_util.h"
#if defined(__aarch64__)
#include <arm_neon.h>
#include <array>
#endif

namespace quixote::detail {
namespace {
#if defined(__aarch64__)
constexpr auto compact_indices = [] {
  std::array<std::array<uint32_t, 4>, 16> indices{};
  for (unsigned mask = 0; mask < 16; ++mask) {
    unsigned selected = 0;
    for (unsigned lane = 0; lane < 4; ++lane) {
      if (mask & (1U << lane)) indices[mask][selected++] = lane;
    }
  }
  return indices;
}();

template <bool Less, bool Nullable = false>
uint64_t SelectInt64(const std::byte* data, uint64_t count, int64_t value,
                     uint32_t* output, const uint8_t* validity = nullptr,
                     uint64_t offset = 0) {
  uint64_t row = 0, selected = 0;
  const auto select_lane = [&] {
    int64_t lane;
    std::memcpy(&lane, data + row * 8, 8);
    output[selected] = row;
    bool keep = Less ? lane < value : lane == value;
    if constexpr (Nullable) keep = keep && bits::GetBit(validity, offset + row);
    selected += keep;
  };
  if constexpr (Nullable) {
    // Align to a validity nibble so every four-row mask needs only one byte.
    for (; row < count && (offset + row) % 4; ++row) select_lane();
  }
  const auto scalar = vdupq_n_s64(value);
  const uint32x4_t weights{1, 2, 4, 8};
  for (; row + 4 <= count; row += 4) {
    int64x2_t a, b;
    std::memcpy(&a, data + row * 8, 16);
    std::memcpy(&b, data + row * 8 + 16, 16);
    const auto c0 = Less ? vcltq_s64(a, scalar) : vceqq_s64(a, scalar);
    const auto c1 = Less ? vcltq_s64(b, scalar) : vceqq_s64(b, scalar);
    const auto flags = vcombine_u32(vmovn_u64(c0), vmovn_u64(c1));
    auto mask = vaddvq_u32(vandq_u32(flags, weights));
    if constexpr (Nullable) {
      const auto bit = offset + row;
      mask &= validity[bit / 8] >> (bit % 8);
    }
    const auto indices = vaddq_u32(vld1q_u32(compact_indices[mask].data()), vdupq_n_u32(row));
    // selected <= row, so this full store stays within the count-sized output.
    vst1q_u32(output + selected, indices);
    selected += std::popcount(mask);
  }
  for (; row < count; ++row) select_lane();
  return selected;
}
#endif

// Raw views borrow the invocation's input or scratch. Integer loads use memcpy
// because foreign Arrow buffers need not be aligned. Booleans in scratch use
// int64 lanes; packing is confined to materialized Arrow output.
Vector ColumnVector(Type type, const Column& column, uint64_t begin = 0) {
  auto kind = type == Type::Utf8 ? Vector::Scalar : type == Type::Boolean ? Vector::Bitmap : (type == Type::Date32 || type == Type::Int32) ? Vector::Integers32 : Vector::Integers;
  if (type.id() == TypeId::Decimal128)
    kind = column.value_width == 4 ? Vector::Decimal32 : column.value_width == 8 ? Vector::Decimal64 : Vector::Decimal128;
  return {kind, column.values.data(), column.validity.size() ? reinterpret_cast<const uint8_t*>(column.validity.data()) : nullptr,
          column.offset + begin, 0, nullptr, 0, type == Type::Utf8 ? &column : nullptr};
}

template <class Fn>
void VisitDecimals(const Vector& vector, Fn fn) {
  if (vector.kind == Vector::DecimalScalar) fn([value = vector.decimal](uint64_t) { return value; });
  else if (vector.kind == Vector::Decimal32) {
    fn([data = vector.values + vector.offset * 4](uint64_t row) {
      int32_t value; std::memcpy(&value, data + row * 4, 4); return Int128(value);
    });
  } else if (vector.kind == Vector::Decimal64) {
    fn([data = vector.values + vector.offset * 8](uint64_t row) {
      int64_t value; std::memcpy(&value, data + row * 8, 8); return Int128(value);
    });
  } else {
    fn([data = vector.values + vector.offset * 16](uint64_t row) {
      Int128 value; std::memcpy(&value, data + row * 16, 16); return value;
    });
  }
}

template <class Fn>
void VisitValues(const Vector& vector, Fn fn) {
  if (vector.kind == Vector::Scalar) fn([value = vector.scalar](uint64_t) { return value; });
  else if (vector.kind == Vector::Bitmap) {
    fn([data = reinterpret_cast<const uint8_t*>(vector.values), offset = vector.offset](uint64_t row) {
      return static_cast<int64_t>(bits::GetBit(data, offset + row));
    });
  } else if (vector.kind == Vector::Integers32) {
    fn([data = vector.values + vector.offset * 4](uint64_t row) {
      int32_t value;
      std::memcpy(&value, data + row * 4, 4);
      return static_cast<int64_t>(value);
    });
  } else {
    fn([data = vector.values + vector.offset * 8](uint64_t row) {
      int64_t value;
      std::memcpy(&value, data + row * 8, 8);
      return value;
    });
  }
}

template <class Fn>
void VisitTypedValues(Type type, const Vector& vector, Fn fn) {
  if (type.id() == TypeId::Decimal128) VisitDecimals(vector, fn);
  else VisitValues(vector, fn);
}

template <class Fn>
void VisitValidity(const Vector& vector, Fn fn) {
  if (!vector.validity) fn([](uint64_t) { return true; });
  else fn([valid = vector.validity, offset = vector.offset](uint64_t row) {
    return bits::GetBit(valid, offset + row);
  });
}

template <class Fn>
void VisitRows(bool filtered, std::span<const uint32_t> selection, Fn fn) {
  if (filtered) fn([data = selection.data()](uint64_t row) { return data[row]; });
  else fn([](uint64_t row) { return row; });
}

struct ArithmeticErrors {
  uint8_t* rows = nullptr;
  bool failed = false;
  void Mark(uint64_t row) noexcept {
    failed = true;
    if (rows) bits::SetBitTo(rows, row, true);
  }
};

template <class Fn>
void VisitBinary(const BoundExpr& expr, const Vector& left, const Vector& right, ArithmeticErrors& errors, Fn fn) {
  const auto op = expr.op;
  const auto operand_type = expr.left->type;
  if (operand_type.id() == TypeId::Decimal128) {
    const auto lhs_scale = operand_type.scale(), rhs_scale = expr.right->type.scale();
    const auto result = expr.type;
    VisitDecimals(left, [&](auto lhs) {
      VisitDecimals(right, [&](auto rhs) {
        if (op == Op::Add) fn([=, &errors](uint64_t row) {
          Int128 value = 0;
          if (!AddDecimal(lhs(row), lhs_scale, rhs(row), rhs_scale, result, value)) errors.Mark(row);
          return value;
        });
        else if (op == Op::Subtract) fn([=, &errors](uint64_t row) {
          Int128 value = 0;
          if (!SubtractDecimal(lhs(row), lhs_scale, rhs(row), rhs_scale, result, value)) errors.Mark(row);
          return value;
        });
        else if (op == Op::Multiply) fn([=, &errors](uint64_t row) {
          Int128 value = 0;
          if (!MultiplyDecimal(lhs(row), rhs(row), result, value)) errors.Mark(row);
          return value;
        });
        else if (lhs_scale == rhs_scale) {
          if (op == Op::Less) fn([=](uint64_t row) { return lhs(row) < rhs(row); });
          else if (op == Op::LessEqual) fn([=](uint64_t row) { return lhs(row) <= rhs(row); });
          else if (op == Op::NotEqual) fn([=](uint64_t row) { return lhs(row) != rhs(row); });
          else fn([=](uint64_t row) { return lhs(row) == rhs(row); });
        } else {
          if (op == Op::Less) fn([=](uint64_t row) { return CompareDecimal(lhs(row), lhs_scale, rhs(row), rhs_scale) < 0; });
          else if (op == Op::LessEqual) fn([=](uint64_t row) { return CompareDecimal(lhs(row), lhs_scale, rhs(row), rhs_scale) <= 0; });
          else if (op == Op::NotEqual) fn([=](uint64_t row) { return CompareDecimal(lhs(row), lhs_scale, rhs(row), rhs_scale) != 0; });
          else fn([=](uint64_t row) { return CompareDecimal(lhs(row), lhs_scale, rhs(row), rhs_scale) == 0; });
        }
      });
    });
    return;
  }
  VisitValues(left, [&](auto lhs) {
    VisitValues(right, [&](auto rhs) {
      if (op == Op::Add) fn([=](uint64_t row) {
        return std::bit_cast<int64_t>(static_cast<uint64_t>(lhs(row)) + static_cast<uint64_t>(rhs(row)));
      });
      else if (op == Op::Subtract) fn([=](uint64_t row) {
        return std::bit_cast<int64_t>(static_cast<uint64_t>(lhs(row)) - static_cast<uint64_t>(rhs(row)));
      });
      else if (op == Op::Multiply) fn([=](uint64_t row) {
        return std::bit_cast<int64_t>(static_cast<uint64_t>(lhs(row)) * static_cast<uint64_t>(rhs(row)));
      });
      else if (operand_type == Type::Date32) {
        if (op == Op::Less) fn([=](uint64_t row) { return int32_t(lhs(row)) < int32_t(rhs(row)); });
        else if (op == Op::LessEqual) fn([=](uint64_t row) { return int32_t(lhs(row)) <= int32_t(rhs(row)); });
        else if (op == Op::NotEqual) fn([=](uint64_t row) { return int32_t(lhs(row)) != int32_t(rhs(row)); });
        else fn([=](uint64_t row) { return int32_t(lhs(row)) == int32_t(rhs(row)); });
      }
      else if (op == Op::Less) fn([=](uint64_t row) { return lhs(row) < rhs(row); });
      else if (op == Op::LessEqual) fn([=](uint64_t row) { return lhs(row) <= rhs(row); });
      else if (op == Op::NotEqual) fn([=](uint64_t row) { return lhs(row) != rhs(row); });
      else fn([=](uint64_t row) { return lhs(row) == rhs(row); });
    });
  });
}

bool IsBooleanOperator(Op op) noexcept {
  return op == Op::And || op == Op::Or || op == Op::Not ||
         op == Op::IsNull || op == Op::IsNotNull;
}

bool IsValid(const Vector& value, uint64_t row) noexcept {
  return !value.validity || bits::GetBit(value.validity, value.offset + row);
}

bool HasError(const Vector& value, uint64_t row) noexcept {
  return value.errors && bits::GetBit(value.errors, row);
}

bool AnyErrors(const Vector& left, const Vector& right, uint64_t count,
               Selection selection, bool strict) {
  if (!left.errors && !right.errors) return false;
  const auto failed = [&](uint64_t row) {
    return (!strict || (IsValid(left, row) && IsValid(right, row))) &&
           (HasError(left, row) || HasError(right, row));
  };
  if (selection) {
    for (auto row : *selection) if (failed(row)) return true;
  } else {
    for (uint64_t row = 0; row < count; ++row) if (failed(row)) return true;
  }
  return false;
}

Vector Evaluate(KernelScratch& scratch, const BoundExpr& expr, std::span<const Column> batch,
                uint64_t begin, uint64_t count, Selection selection) {
  if (expr.op == Op::Literal) {
    if (expr.type.id() == TypeId::Decimal128) return {.kind = Vector::DecimalScalar, .decimal = expr.decimal};
    return {.scalar = expr.value, .string_literal = expr.text};
  }
  if (expr.op == Op::Column) return ColumnVector(expr.type, batch[expr.column], begin);
  const auto slot = scratch.next++;
  if (slot == scratch.slots.size()) scratch.slots.emplace_back(scratch.slots.get_allocator().resource());
  const auto left = Evaluate(scratch, *expr.left, batch, begin, count, selection);
  const auto right = expr.right ? Evaluate(scratch, *expr.right, batch, begin, count, selection) : Vector{};
  // Recursion may move descriptors, but never the payloads in their PMR vectors.
  auto& output = scratch.slots[slot];
  const bool decimal = expr.type.id() == TypeId::Decimal128;
  if (decimal) output.decimals.resize(count); else output.values.resize(count);
  const bool checked = decimal && (expr.op == Op::Add || expr.op == Op::Subtract || expr.op == Op::Multiply);
  ArithmeticErrors errors;
  if (ExtendedOp(expr) || checked || left.errors || right.errors) {
    output.errors.assign((count + 7) / 8, 0);
    errors.rows = output.errors.data();
  }
  const bool null_test = expr.op == Op::IsNull || expr.op == Op::IsNotNull;
  uint8_t* validity = nullptr;
  if (!null_test && (left.validity || right.validity)) {
    output.validity.resize((count + 7) / 8);
    validity = output.validity.data();
  }
  if (ExtendedOp(expr)) {
    EvaluateExtended(expr, left, right, count, selection, output, validity, errors.rows, errors.failed);
  } else if (null_test) {
    for (uint64_t row = 0; row < count; ++row)
      output.values[row] = IsValid(left, row) == (expr.op == Op::IsNotNull);
  } else if (expr.op == Op::Not) {
    VisitValues(left, [&](auto get) {
      for (uint64_t row = 0; row < count; ++row) output.values[row] = !get(row);
    });
    if (validity)
      for (uint64_t row = 0; row < count; ++row) bits::SetBitTo(validity, row, IsValid(left, row));
  } else if (expr.op == Op::And || expr.op == Op::Or) {
    const bool conjunction = expr.op == Op::And;
    VisitValues(left, [&](auto lhs) {
      VisitValues(right, [&](auto rhs) {
        for (uint64_t row = 0; row < count; ++row) {
          const bool a = lhs(row), b = rhs(row);
          output.values[row] = conjunction ? a && b : a || b;
          if (validity) {
            const bool av = IsValid(left, row), bv = IsValid(right, row);
            bits::SetBitTo(validity, row, (av && bv) ||
                (av && a != conjunction) || (bv && b != conjunction));
          }
        }
      });
    });
  } else {
    VisitBinary(expr, left, right, errors, [&](auto get) {
      if (expr.left->type.id() == TypeId::Decimal128) {
        VisitRows(selection.has_value(), selection.value_or(std::span<const uint32_t>{}), [&](auto index) {
          VisitValidity(left, [&](auto lhs) {
            VisitValidity(right, [&](auto rhs) {
              const auto rows = selection ? selection->size() : count;
              if (decimal) {
                for (uint64_t i = 0; i < rows; ++i) {
                  const auto row = index(i);
                  output.decimals[row] = lhs(row) && rhs(row) ? get(row) : 0;
                }
              } else {
                for (uint64_t i = 0; i < rows; ++i) {
                  const auto row = index(i);
                  output.values[row] = lhs(row) && rhs(row) ? get(row) : 0;
                }
              }
            });
          });
        });
      } else {
        for (uint64_t row = 0; row < count; ++row) output.values[row] = get(row);
      }
    });
    if (validity) {
      VisitValidity(left, [&](auto lhs) {
        VisitValidity(right, [&](auto rhs) {
          for (uint64_t row = 0; row < count; ++row) bits::SetBitTo(validity, row, lhs(row) && rhs(row));
        });
      });
    }
  }
  bool failed = errors.failed;
  if (left.errors || right.errors) {
    const bool eager = null_test || expr.op == Op::And || expr.op == Op::Or;
    VisitRows(selection.has_value(), selection.value_or(std::span<const uint32_t>{}), [&](auto index) {
      const auto rows = selection ? selection->size() : count;
      for (uint64_t i = 0; i < rows; ++i) {
        const auto row = index(i);
        if ((eager || !validity || bits::GetBit(validity, row)) &&
            (HasError(left, row) || HasError(right, row))) {
          bits::SetBitTo(output.errors.data(), row, true);
          // Poison is never null: an arbitrary failed value must not hide its
          // own error through three-valued logic in a parent expression.
          if (validity) bits::SetBitTo(validity, row, true);
          failed = true;
        }
      }
    });
  }
  scratch.next = slot + 1;
  Vector result{decimal ? Vector::Decimal128 : Vector::Integers,
      decimal ? reinterpret_cast<const std::byte*>(output.decimals.data()) : reinterpret_cast<const std::byte*>(output.values.data()), validity};
  if (failed) result.errors = output.errors.data();
  return result;
}

// Fuse strict roots with their consumers; only nested expressions and the
// three-valued operators need temporary vectors. Report failures at the root.
template <class Fn>
void VisitExpression(KernelScratch& scratch, const BoundExpr& expr, std::span<const Column> batch,
                     uint64_t begin, uint64_t count, Selection selection, Fn fn) {
  scratch.next = 0;
  ArithmeticErrors errors;
  if (expr.op == Op::Column || expr.op == Op::Literal || IsBooleanOperator(expr.op) || ExtendedOp(expr)) {
    const auto vector = Evaluate(scratch, expr, batch, begin, count, selection);
    if (AnyErrors(vector, {}, count, selection, false))
      throw EngineError(ErrorCode::Invalid, "decimal arithmetic overflow");
    VisitTypedValues(expr.type, vector, [&](auto get) { VisitValidity(vector, [&](auto valid) { fn(get, valid); }); });
  } else {
    const auto left = Evaluate(scratch, *expr.left, batch, begin, count, selection);
    const auto right = Evaluate(scratch, *expr.right, batch, begin, count, selection);
    if (AnyErrors(left, right, count, selection, true))
      throw EngineError(ErrorCode::Invalid, "decimal arithmetic overflow");
    VisitBinary(expr, left, right, errors, [&](auto get) {
      VisitValidity(left, [&](auto lhs) {
        VisitValidity(right, [&](auto rhs) { fn(get, [=](uint64_t row) { return lhs(row) && rhs(row); }); });
      });
    });
  }
  if (errors.failed) throw EngineError(ErrorCode::Invalid, "decimal arithmetic overflow");
}

// Lookups consume 64-bit lanes. Strings use context-local IDs and floats use
// one representation for zero and one for NaN across every lookup backend.
template <class Fn>
void VisitGroupKey(GroupState& groups, KernelScratch& scratch, const BoundExpr& expr,
                   std::span<const Column> batch, uint64_t begin, uint64_t count,
                   Selection selection, Fn fn) {
  if (expr.type != Type::Utf8 && expr.type != Type::Float64) {
    VisitExpression(scratch, expr, batch, begin, count, selection, fn);
    return;
  }
  scratch.next = 0;
  const auto v = Evaluate(scratch, expr, batch, begin, count, selection);
  if (AnyErrors(v, {}, count, selection, false))
    throw EngineError(ErrorCode::Invalid, "group key overflow");
  fn([&](uint64_t row) -> int64_t {
    if (expr.type == Type::Utf8) return groups.strings.Intern(*ReadString(v, row));
    const auto value = std::bit_cast<double>(static_cast<int64_t>(ReadLane(v, row)));
    return std::bit_cast<int64_t>(std::isnan(value) ? std::numeric_limits<double>::quiet_NaN() :
                                  value == 0 ? 0.0 : value);
  }, [&](uint64_t row) { return IsValid(v, row); });
}

struct OutputColumn {
  OutputColumn(const std::shared_ptr<QueryBudget>& budget, const Field& field, uint64_t rows,
               uint8_t value_width = 0) {
    const auto bitmap_bytes = (rows + 7) / 8;
    const auto value_bytes = field.type == Type::Boolean ? bitmap_bytes :
        CheckedSize(rows, value_width ? value_width : ValueBitWidth(field.type) / 8);
    values = MutableBuffer::Allocate(budget, value_bytes);
    data = values.data();
    if (field.type == Type::Boolean && value_bytes) std::memset(data, 0, value_bytes);
    if (field.nullable) {
      validity = MutableBuffer::Allocate(budget, bitmap_bytes);
      valid = reinterpret_cast<uint8_t*>(validity.data());
      if (bitmap_bytes) std::memset(valid, 0, bitmap_bytes);
    }
  }
  Column Finish() { return {std::move(values).Freeze(), std::move(validity).Freeze(), 0}; }
  MutableBuffer values, validity;
  std::byte* data;
  uint8_t* valid = nullptr;
};

// Keep ownership/allocation outside template dispatch. Only raw loops are
// specialized for input representation, nullability and selection.
template <class GetRow, class GetValue, class IsValid>
void Write(OutputColumn& output, Type type, uint64_t rows,
           GetRow index, GetValue get, IsValid is_valid) {
  if (output.valid) {
    auto* validity = output.valid;
    for (uint64_t row = 0; row < rows; ++row) bits::SetBitTo(validity, row, is_valid(index(row)));
  }
  auto* values = output.data;
  if (type == Type::Boolean) {
    for (uint64_t row = 0; row < rows; ++row) {
      bits::SetBitTo(reinterpret_cast<uint8_t*>(values), row, get(index(row)) != 0);
    }
  } else if (type == Type::Date32 || type == Type::Int32) {
    for (uint64_t row = 0; row < rows; ++row) {
      const int32_t value = get(index(row));
      std::memcpy(values + row * 4, &value, 4);
    }
  } else if (type.id() == TypeId::Decimal128) {
    for (uint64_t row = 0; row < rows; ++row) {
      const auto source = index(row);
      const Int128 value = is_valid(source) ? get(source) : 0;
      std::memcpy(values + row * 16, &value, 16);
    }
  } else {
    for (uint64_t row = 0; row < rows; ++row) {
      const int64_t value = get(index(row));
      std::memcpy(values + row * 8, &value, 8);
    }
  }
}
}  // namespace

std::span<const uint32_t> SelectRows(KernelScratch& scratch, const BoundPlan& plan,
    std::span<const Column> input,
    uint64_t begin, uint64_t count, std::pmr::vector<uint32_t>& selection) {
  if (plan.predicates.empty() || count == 0) return {};
  if (selection.size() < count) {
    // Discard old indices and reserve directly; growth must not double scratch capacity.
    selection.clear();
    selection.reserve(count);
    selection.resize(count);
  }
  uint64_t active = count;
  bool first = true;
  for (const auto& predicate : plan.predicates) {
    uint64_t selected = 0;
    auto* output = selection.data();
#if defined(__aarch64__) || defined(QUIXOTE_HAS_AVX2_SELECTION)
    if (
#if defined(QUIXOTE_HAS_AVX2_SELECTION)
        __builtin_cpu_supports("avx2") && __builtin_cpu_supports("popcnt") &&
#endif
        first && (predicate->op == Op::Less || predicate->op == Op::Equal) &&
        predicate->left->op == Op::Column && predicate->left->type == Type::Int64 &&
        predicate->right->op == Op::Literal
#if defined(QUIXOTE_HAS_AVX2_SELECTION)
        && input[predicate->left->column].validity.size() == 0
#endif
        ) {
      const auto& column = input[predicate->left->column];
      const auto* data = column.values.data() + (column.offset + begin) * 8;
#if defined(QUIXOTE_HAS_AVX2_SELECTION)
      selected = SelectInt64Avx2(data, count, predicate->right->value,
                               predicate->op == Op::Less, output);
#else
      if (column.validity.size()) {
        const auto* valid = reinterpret_cast<const uint8_t*>(column.validity.data());
        const auto offset = column.offset + begin;
        selected = predicate->op == Op::Less
            ? SelectInt64<true, true>(data, count, predicate->right->value, output, valid, offset)
            : SelectInt64<false, true>(data, count, predicate->right->value, output, valid, offset);
      } else {
        selected = predicate->op == Op::Less
            ? SelectInt64<true>(data, count, predicate->right->value, output)
            : SelectInt64<false>(data, count, predicate->right->value, output);
      }
#endif
      active = selected;
      if (selected == 0) break;
      first = false;
      continue;
    }
#endif
    VisitRows(!first, std::span<const uint32_t>(selection.data(), active), [&](auto index) {
      VisitExpression(scratch, *predicate, input, begin, count,
          first ? Selection{} : Selection{std::span<const uint32_t>(selection.data(), active)}, [&](auto get, auto is_valid) {
        for (uint64_t i = 0; i < active; ++i) {
          const auto row = index(i);
          output[selected] = row;
          selected += is_valid(row) && get(row) != 0;
        }
      });
    });
    active = selected;
    if (selected == 0) break;
    first = false;
  }
  return {selection.data(), active};
}

Column GatherColumn(const std::shared_ptr<QueryBudget>& budget, const Field& field,
                    const Column& column, std::span<const uint32_t> selection, bool preserve_storage) {
  if (field.type == Type::Utf8)
    return MakeStrings(budget, selection.size(), [&](size_t i) { return StringAt(column, selection[i]); });
  if (selection.empty()) return {};
  if (preserve_storage && column.value_width && field.type.precision() <= 18) {
    OutputColumn output(budget, field, selection.size(), column.value_width);
    const auto* validity = reinterpret_cast<const uint8_t*>(column.validity.data());
    for (std::size_t row = 0; row < selection.size(); ++row) {
      const auto index = column.offset + selection[row];
      const bool valid = !column.validity.size() || bits::GetBit(validity, index);
      auto* value = output.data + row * column.value_width;
      if (valid) std::memcpy(value, column.values.data() + index * column.value_width, column.value_width);
      else std::memset(value, 0, column.value_width);
      if (output.valid) bits::SetBitTo(output.valid, row, valid);
    }
    auto result = output.Finish();
    result.value_width = column.value_width;
    return result;
  }
  OutputColumn output(budget, field, selection.size());
  const auto vector = ColumnVector(field.type, column);
  VisitTypedValues(field.type, vector, [&](auto get) {
    VisitValidity(vector, [&](auto valid) {
      Write(output, field.type, selection.size(),
            [selection](uint64_t row) { return selection[row]; }, get, valid);
    });
  });
  return output.Finish();
}

Batch Project(const std::shared_ptr<QueryBudget>& budget, BudgetResource* resource,
    KernelScratch& scratch, const BoundPlan& plan, std::span<const Column> input,
    uint64_t begin, uint64_t count, Selection selection, bool preserve_storage) {
  const bool filtered = selection.has_value();
  const auto rows = filtered ? selection->size() : count;
  std::pmr::vector<Column> columns(resource);
  columns.reserve(plan.values.size());
  for (std::size_t c = 0; c < plan.values.size(); ++c) {
    const auto& expr = *plan.values[c];
    if (expr.type == Type::Utf8 && expr.op == Op::Literal) {
      columns.push_back(MakeStrings(budget, rows, [&](size_t) { return StringValue(expr.text); }));
      continue;
    }
    const bool narrow = expr.op == Op::Column && preserve_storage &&
        input[expr.column].value_width && expr.type.precision() <= 18;
    if (expr.op == Op::Column && (!input[expr.column].value_width || narrow)) {
      auto column = input[expr.column];
      column.offset += begin;
      columns.push_back(filtered ? GatherColumn(budget, plan.schema.fields[c], column, *selection, true) :
                                   std::move(column));
    } else {
      OutputColumn output(budget, plan.schema.fields[c], rows);
      VisitRows(filtered, selection.value_or(std::span<const uint32_t>{}), [&](auto index) {
        VisitExpression(scratch, expr, input, begin, count, selection, [&](auto get, auto valid) {
          Write(output, plan.schema.fields[c].type, rows, index, get, valid);
        });
      });
      columns.push_back(output.Finish());
    }
  }
  return preserve_storage ? MakeSinkBatch(budget, plan.schema, rows, columns) :
                            MakeBatch(budget, plan.schema, rows, columns);
}

void Accumulate(KernelScratch& scratch, const BoundPlan& plan, std::span<const Column> input,
    uint64_t begin, uint64_t count, Selection selection,
    std::span<Accumulator> state, std::span<DecimalSum> decimals) {
  const bool filtered = selection.has_value();
  const auto rows = filtered ? selection->size() : count;
  if (!rows) return;
  for (std::size_t c = 0; c < plan.values.size(); ++c) {
    const auto& expr = *plan.values[c];
    if (expr.op == Op::CountRows) { state[c].count += rows; continue; }
    auto& accumulator = state[c];
    if (ExtendedAggregate(expr)) {
      scratch.next = 0;
      auto v = Evaluate(scratch, *expr.left, input, begin, count, selection);
      if (AnyErrors(v, {}, count, selection, false)) throw EngineError(ErrorCode::Invalid, "aggregate operand overflow");
      for (size_t r = 0; r < rows; ++r)
        AccumulateExtended(expr,v,selection ? (*selection)[r] : r, accumulator,
                           WideAggregate(expr) ? &decimals[c] : nullptr, scratch.strings);
      continue;
    }
    VisitRows(filtered, selection.value_or(std::span<const uint32_t>{}), [&](auto index) {
      VisitExpression(scratch, *expr.left, input, begin, count, selection, [&](auto get, auto is_valid) {
        if (expr.op == Op::Count) {
          for (uint64_t row = 0; row < rows; ++row) accumulator.count += is_valid(index(row));
        } else if (expr.type.id() == TypeId::Decimal128) {
          uint64_t valid_count = 0;
          for (uint64_t row = 0; row < rows; ++row) {
            const auto i = index(row);
            if (is_valid(i)) { decimals[c].Add(get(i)); ++valid_count; }
          }
          if (valid_count > UINT64_MAX - accumulator.count)
            throw EngineError(ErrorCode::Invalid, "decimal sum row count overflow");
          accumulator.count += valid_count;
        } else {
          uint64_t sum = 0, valid_count = 0;
          for (uint64_t row = 0; row < rows; ++row) {
            const auto i = index(row);
            const bool valid = is_valid(i);
            valid_count += valid;
            sum += valid ? static_cast<uint64_t>(get(i)) : 0;
          }
          accumulator.sum += sum;
          accumulator.count += valid_count;
        }
      });
    });
  }
}

void AccumulateGroups(KernelScratch& scratch, const BoundPlan& plan, std::span<const Column> input,
    uint64_t begin, uint64_t count, Selection selection, GroupState& groups) {
  const auto rows = selection ? selection->size() : count;
  if (!rows) return;
  const auto keys = plan.keys.size(), aggregates = plan.values.size();
  auto& work = groups.scratch;
  work.ids.resize(rows);
#if defined(QUIXOTE_EXPERIMENTAL_ACERO_GROUPING)
  if (keys == 1) {
    const auto capacity = std::min<uint64_t>(rows, SwissTable::kMiniBatchLength);
    work.keys.resize(capacity);
    work.valid.resize(capacity);
    work.hashes.resize(capacity);
    auto* key_data = work.keys.data();
    auto* validity = work.valid.data();
    auto* hashes = work.hashes.data();
    auto* group_ids = work.ids.data();
    VisitRows(selection.has_value(), selection.value_or(std::span<const uint32_t>{}), [&](auto index) {
      VisitGroupKey(groups, scratch, *plan.keys[0], input, begin, count, selection, [=, &groups](auto get, auto valid) {
        for (uint64_t first = 0; first < rows; first += capacity) {
          const auto n = std::min(capacity, rows - first);
          for (uint64_t r = 0; r < n; ++r) {
            const auto row = index(first + r);
            const bool present = valid(row);
            const int64_t value = present ? get(row) : 0;
            key_data[r] = value;
            validity[r] = present;
            hashes[r] = HashNumericGroupKey(value, present);
          }
          groups.Map({key_data, n}, {validity, n}, {hashes, n}, {group_ids + first, n});
        }
      });
    });
  } else {
    work.keys.resize(CheckedSize(rows, keys));
    work.valid.resize(work.keys.size());
    work.hashes.resize(rows);
    auto* key_data = work.keys.data();
    auto* validity = work.valid.data();
    auto* hashes = work.hashes.data();
    for (std::size_t c = 0; c < keys; ++c) {
      VisitRows(selection.has_value(), selection.value_or(std::span<const uint32_t>{}), [&](auto index) {
        VisitGroupKey(groups, scratch, *plan.keys[c], input, begin, count, selection, [=](auto get, auto valid) {
          for (std::size_t r = 0; r < rows; ++r) {
            const auto row = index(r);
            const bool present = valid(row);
            const int64_t value = present ? get(row) : 0;
            key_data[r * keys + c] = value;
            validity[r * keys + c] = present;
            const auto hash = HashNumericGroupKey(value, present);
            hashes[r] = c == 0 ? hash : CombineGroupHashes(hashes[r], hash);
          }
        });
      });
    }
    groups.Map(work.keys, work.valid, work.hashes, work.ids);
  }
#else
  if (keys == 1) {
    auto* ids = work.ids.data();
    VisitRows(selection.has_value(), selection.value_or(std::span<const uint32_t>{}), [&](auto index) {
      VisitGroupKey(groups, scratch, *plan.keys[0], input, begin, count, selection, [&](auto get, auto valid) {
        for (std::size_t r = 0; r < rows; ++r) {
          const auto row = index(r);
          const bool present = valid(row);
          ids[r] = groups.FindOne(present ? get(row) : 0, present);
        }
      });
    });
  } else {
    work.keys.resize(CheckedSize(rows, keys));
    work.valid.resize(work.keys.size());
    work.hashes.assign(rows, 0);
    for (std::size_t c = 0; c < keys; ++c) {
      VisitRows(selection.has_value(), selection.value_or(std::span<const uint32_t>{}), [&](auto index) {
        VisitGroupKey(groups, scratch, *plan.keys[c], input, begin, count, selection, [&](auto get, auto valid) {
          for (std::size_t r = 0; r < rows; ++r) {
            const auto row = index(r);
            const bool present = valid(row);
            const int64_t value = present ? get(row) : 0;
            work.keys[r * keys + c] = value;
            work.valid[r * keys + c] = present;
            work.hashes[r] = HashGroupKey(work.hashes[r], value, present);
          }
        });
      });
    }
    for (std::size_t r = 0; r < rows; ++r) {
      work.ids[r] = groups.FindOrInsert(std::span(work.keys).subspan(r * keys, keys),
                                      std::span(work.valid).subspan(r * keys, keys), work.hashes[r]);
    }
  }
#endif
  auto* state = groups.accumulators().data();
  const auto* ids = work.ids.data();
  for (std::size_t c = 0; c < aggregates; ++c) {
    const auto& expr = *plan.values[c];
    if (ExtendedAggregate(expr)) {
      scratch.next = 0;
      auto v = Evaluate(scratch,*expr.left,input,begin,count,selection);
      if (AnyErrors(v, {}, count, selection, false)) throw EngineError(ErrorCode::Invalid, "aggregate operand overflow");
      for (size_t r = 0; r < rows; ++r) {
        auto id = ids[r];
        AccumulateExtended(expr,v,selection ? (*selection)[r] : r,state[size_t(id)*aggregates+c],
                           WideAggregate(expr) ? &groups.Decimal(id,c) : nullptr, groups.strings);
      }
      continue;
    }
    if (expr.op == Op::CountRows) {
      for (std::size_t r = 0; r < rows; ++r) ++state[std::size_t(ids[r]) * aggregates + c].count;
      continue;
    }
    VisitRows(selection.has_value(), selection.value_or(std::span<const uint32_t>{}), [&](auto index) {
      VisitExpression(scratch, *expr.left, input, begin, count, selection, [&](auto get, auto valid) {
        if (expr.op == Op::Count) {
          for (std::size_t r = 0; r < rows; ++r)
            state[std::size_t(ids[r]) * aggregates + c].count += valid(index(r));
        } else if (expr.type.id() == TypeId::Decimal128) {
          bool failed = false;
          for (std::size_t r = 0; r < rows; ++r) {
            const auto row = index(r);
            if (valid(row)) {
              auto& target = state[std::size_t(ids[r]) * aggregates + c];
              failed |= ++target.count == 0;
              groups.Decimal(ids[r], c).Add(get(row));
            }
          }
          if (failed) throw EngineError(ErrorCode::Invalid, "decimal sum row count overflow");
        } else {
          for (std::size_t r = 0; r < rows; ++r) {
            const auto row = index(r);
            auto& target = state[std::size_t(ids[r]) * aggregates + c];
            const bool present = valid(row);
            target.count += present;
            target.sum += present ? static_cast<uint64_t>(get(row)) : 0;
          }
        }
      });
    });
  }
}

Batch ReduceGroups(const std::shared_ptr<QueryBudget>& budget, BudgetResource* resource,
    const BoundPlan& plan, const GroupState& groups, std::size_t begin, std::size_t count) {
  std::pmr::vector<Column> columns(resource);
  columns.reserve(plan.schema.fields.size());
  for (std::size_t c = 0; c < plan.keys.size(); ++c) {
    if (plan.keys[c]->type == Type::Utf8) {
      columns.push_back(MakeStrings(budget,count,[&](size_t r) -> StringValue {
        if (!groups.Valid(begin+r)[c]) return {};
        return groups.strings.Get(groups.Key(begin+r)[c]);
      }));
      continue;
    }
    OutputColumn output(budget, plan.schema.fields[c], count);
    Write(output, plan.schema.fields[c].type, count, [](auto r) { return r; },
        [&](auto r) { return groups.Key(begin + r)[c]; },
        [&](auto r) { return groups.Valid(begin + r)[c] != 0; });
    columns.push_back(output.Finish());
  }
  const auto aggregates = plan.values.size();
  for (std::size_t c = 0; c < aggregates; ++c) {
    const auto& field = plan.schema.fields[plan.keys.size() + c];
    const bool sum = plan.values[c]->op == Op::Sum;
    const auto* state = groups.accumulators().data() + begin * aggregates + c;
    const auto& expr = *plan.values[c];
    if (field.type == Type::Utf8) {
      columns.push_back(MakeStrings(budget,count,[&](size_t r) -> StringValue {
        auto& a = state[r*aggregates];
        return a.count ? StringValue(groups.strings.Get(a.sum)) : std::nullopt;
      }));
      continue;
    }
    OutputColumn output(budget, field, count);
    if (ExtendedAggregate(expr)) {
      Write(output,field.type,count,[](auto r){return r;},[&](auto r){
        return FinishExtended(expr,state[r*aggregates],WideAggregate(expr) ? &groups.Decimal(begin+r,c) : nullptr);
      },[&](auto r){return state[r*aggregates].count != 0;});
    } else if (field.type.id() == TypeId::Decimal128) {
      bool failed = false;
      Write(output, field.type, count, [](auto r) { return r; },
          [&](auto r) {
            Int128 value = 0;
            failed |= !groups.Decimal(begin + r, c).Get(field.type, value);
            return value;
          }, [=](auto r) { return state[r * aggregates].count != 0; });
      if (failed) throw EngineError(ErrorCode::Invalid, "decimal sum overflow");
    } else {
      Write(output, field.type, count, [](auto r) { return r; },
          [=](auto r) { return std::bit_cast<int64_t>(sum ? state[r * aggregates].sum : state[r * aggregates].count); },
          [=](auto r) { return !sum || state[r * aggregates].count != 0; });
    }
    columns.push_back(output.Finish());
  }
  return MakeBatch(budget, plan.schema, count, columns);
}

Batch Reduce(const std::shared_ptr<QueryBudget>& budget, BudgetResource* resource,
    const BoundPlan& plan, std::span<const Accumulator> state, std::span<const DecimalSum> decimals, const StringPool& strings) {
  std::pmr::vector<Column> columns(resource);
  columns.reserve(plan.values.size());
  for (std::size_t c = 0; c < plan.values.size(); ++c) {
    const auto sum = plan.values[c]->op == Op::Sum;
    const bool valid = !sum || state[c].count != 0;
    const auto value = std::bit_cast<int64_t>(sum ? state[c].sum : state[c].count);
    const auto& expr = *plan.values[c];
    if (expr.type == Type::Utf8) {
      columns.push_back(MakeStrings(budget,1,[&](size_t) -> StringValue {
        return state[c].count ? StringValue(strings.Get(state[c].sum)) : std::nullopt;
      }));
      continue;
    }
    OutputColumn output(budget, plan.schema.fields[c], 1);
    if (ExtendedAggregate(expr)) {
      auto result = FinishExtended(expr,state[c],WideAggregate(expr) ? &decimals[c] : nullptr);
      Write(output,expr.type,1,[](auto r){return r;},[&](auto){return result;},[&](auto){return state[c].count != 0;});
      columns.push_back(output.Finish());
      continue;
    }
    if (plan.values[c]->type.id() == TypeId::Decimal128) {
      Int128 decimal = 0;
      if (valid && !decimals[c].Get(plan.values[c]->type, decimal))
        throw EngineError(ErrorCode::Invalid, "decimal sum overflow");
      Write(output, plan.schema.fields[c].type, 1, [](uint64_t row) { return row; },
            [=](uint64_t) { return decimal; }, [=](uint64_t) { return valid; });
    } else {
      Write(output, plan.schema.fields[c].type, 1, [](uint64_t row) { return row; },
            [=](uint64_t) { return value; }, [=](uint64_t) { return valid; });
    }
    columns.push_back(output.Finish());
  }
  return MakeBatch(budget, plan.schema, 1, columns);
}
}  // namespace quixote::detail
