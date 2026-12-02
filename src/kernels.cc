// SPDX-License-Identifier: Apache-2.0
#include "kernels_visit.h"
#include "nested.h"

namespace quixote::detail {
// Raw views borrow the invocation's input or scratch. Integer loads use memcpy
// because foreign Arrow buffers need not be aligned. Booleans in scratch use
// int64 lanes; packing is confined to materialized Arrow output.
Vector ColumnVector(const Type& type, const Column& column, uint64_t begin) {
  Vector::Kind kind;
  if (type.is_nested()) return {.validity = reinterpret_cast<const uint8_t*>(column.validity.data()),
      .offset = column.offset + begin, .nested_column = &column};
  switch (type.id()) {
    case TypeId::kLargeBinary: case TypeId::kLargeUtf8:
    case TypeId::Binary: case TypeId::Utf8: kind = Vector::Scalar; break;
    case TypeId::Boolean: kind = Vector::Bitmap; break;
    case TypeId::Date32: case TypeId::Int32: case TypeId::Float32: kind = Vector::Integers32; break;
    case TypeId::Int8: kind = Vector::Int8; break;
    case TypeId::Int16: kind = Vector::Int16; break;
    case TypeId::UInt8: kind = Vector::UInt8; break;
    case TypeId::UInt16: kind = Vector::UInt16; break;
    case TypeId::UInt32: kind = Vector::UInt32; break;
    case TypeId::UInt64: kind = Vector::UInt64; break;
    case TypeId::Decimal128:
      kind = column.value_width == 4 ? Vector::Decimal32 : column.value_width == 8 ? Vector::Decimal64 : Vector::Decimal128;
      break;
    default: kind = Vector::Integers; break;
  }
  return {kind, column.values.data(), column.validity.size() ? reinterpret_cast<const uint8_t*>(column.validity.data()) : nullptr,
          column.offset + begin, 0, nullptr, 0, type.has_byte_offsets() ? &column : nullptr};
}

namespace {
bool HasError(const Vector& value, uint64_t row) noexcept {
  return value.errors && bits::GetBit(value.errors, row);
}
}  // namespace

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
                uint64_t begin, uint64_t count, Selection selection, bool narrow_decimals) {
  if (expr.op == Op::Literal) {
    if (expr.type.id() == TypeId::Decimal128) return {.kind = Vector::DecimalScalar, .decimal = expr.decimal};
    if (expr.type == Type::UInt64) return {.kind = Vector::DecimalScalar, .decimal = static_cast<uint64_t>(expr.value)};
    return {.scalar = expr.value, .string_literal = expr.text};
  }
  if (expr.op == Op::Column) return ColumnVector(expr.type, batch[expr.column], begin);
  const auto slot = scratch.next++;
  if (slot == scratch.slots.size()) scratch.slots.emplace_back(scratch.slots.get_allocator().resource());
  if (expr.op >= Op::StructPack || expr.type.is_nested() ||
      ((expr.op == Op::Equal || expr.op == Op::NotEqual) && expr.left->type.is_nested()))
    return EvaluateNested(scratch, slot, expr, batch, begin, count, selection);
  const auto left = Evaluate(scratch, *expr.left, batch, begin, count, selection, narrow_decimals);
  if (expr.op == Op::Cast && expr.left->type.has_byte_offsets() && expr.type.has_byte_offsets()) {
    if (expr.type.offset_width() == 8) return left;
    // A conditional can discard an oversized value. Carry the failure on its
    // lane until the parent selects a value or materializes the output.
    auto result = left;
    auto& errors = scratch.slots[slot].errors;
    errors.assign((count + 7) / 8, 0);
    for (size_t i = 0; i < (selection ? selection->size() : count); ++i) {
      const auto row = selection ? (*selection)[i] : i;
      if (HasError(left, row) || (IsValid(left, row) && ReadString(left, row)->size() > INT32_MAX)) {
        bits::SetBitTo(errors.data(), row, true);
        result.errors = errors.data();
      }
    }
    return result;
  }
  const auto right = expr.right ? Evaluate(scratch, *expr.right, batch, begin, count, selection, narrow_decimals) : Vector{};
  if (expr.op >= Op::IfElse) {
    const auto other = expr.otherwise ? Evaluate(scratch, *expr.otherwise, batch, begin, count, selection, narrow_decimals) : Vector{};
    // Substrings, trims and conditional arms can borrow a descendant's bytes.
    if (!expr.type.has_byte_offsets() || OwnsStringBytes(expr.op)) scratch.next = slot + 1;
    return EvaluateExprOp(expr, left, right, other, count, selection, scratch.slots[slot]);
  }
  // Recursion may move descriptors, but never the payloads in their PMR vectors.
  auto& output = scratch.slots[slot];
  const bool decimal = expr.type.id() == TypeId::Decimal128;
  if (narrow_decimals && decimal && TryDecimal64(expr, left, right, count, output)) {
    scratch.next = slot + 1;
    return {Vector::Decimal64, reinterpret_cast<const std::byte*>(output.values.data())};
  }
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
    if (expr.left->type.id() == TypeId::Decimal128) {
      const auto rows = selection ? selection->size() : count;
      VisitDecimalBinary(expr, left, right, errors, [&](auto get) {
        VisitRows(selection.has_value(), selection.value_or(std::span<const uint32_t>{}), [&](auto index) {
          VisitBinaryValidity(left, right, [&](auto valid) {
            auto write = [&](auto& values) {
              for (uint64_t i = 0; i < rows; ++i) {
                const auto row = index(i);
                values[row] = valid(row) ? get(row) : 0;
              }
            };
            if (decimal) write(output.decimals);
            else write(output.values);
          });
        });
      });
    } else {
      VisitIntegerBinary(expr, left, right, [&](auto get) {
        for (uint64_t row = 0; row < count; ++row) output.values[row] = get(row);
      });
    }
    if (validity) {
      VisitBinaryValidity(left, right, [&](auto valid) {
        for (uint64_t row = 0; row < count; ++row) bits::SetBitTo(validity, row, valid(row));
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
  Vector result{decimal ? Vector::Decimal128 : expr.type == Type::UInt64 ? Vector::UInt64 : Vector::Integers,
      decimal ? reinterpret_cast<const std::byte*>(output.decimals.data()) : reinterpret_cast<const std::byte*>(output.values.data()), validity};
  if (failed) result.errors = output.errors.data();
  return result;
}
}  // namespace quixote::detail
