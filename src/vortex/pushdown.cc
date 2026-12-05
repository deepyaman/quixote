// SPDX-License-Identifier: MIT
// Only forms whose Vortex semantics match Quixote's exactly are translated:
// comparisons of a column with a literal of the column's own type, AND, and
// (with the research LIKE patch) LIKE-family string matches without escapes.
// SQL nulls compare as null in both engines, so null rows are dropped alike.
#include "vortex/pushdown.h"

namespace quixote::detail::vortex {
namespace {
using Expression = std::optional<ExpressionHandle>;

struct ScalarHandle {
  vx_scalar* value = nullptr;
  ~ScalarHandle() {
    if (value) vx_scalar_free(value);
  }
};

Expression Column(const BoundExpr& expr, std::span<const Field> columns) {
  if (expr.op != Op::Column || expr.column >= columns.size()) return std::nullopt;
  ExpressionHandle root(vx_expression_root());
  ExpressionHandle item(vx_expression_get_item(View(columns[expr.column].name), root.get()));
  if (!item) return std::nullopt;
  return item;
}

// A literal typed like the column it is compared with.
Expression Literal(const BoundExpr& literal, const Type& type) {
  if (literal.op != Op::Literal || !(literal.type == type)) return std::nullopt;
  ScalarHandle scalar;
  ErrorSlot error;
  switch (type.id()) {
    case TypeId::Int64: scalar.value = vx_scalar_new_i64(literal.value, true); break;
    case TypeId::Int32: scalar.value = vx_scalar_new_i32(static_cast<int32_t>(literal.value), true); break;
    case TypeId::Int16: scalar.value = vx_scalar_new_i16(static_cast<int16_t>(literal.value), true); break;
    case TypeId::Int8: scalar.value = vx_scalar_new_i8(static_cast<int8_t>(literal.value), true); break;
    case TypeId::UInt64: scalar.value = vx_scalar_new_u64(static_cast<uint64_t>(literal.value), true); break;
    case TypeId::UInt32: scalar.value = vx_scalar_new_u32(static_cast<uint32_t>(literal.value), true); break;
    case TypeId::Utf8: scalar.value = vx_scalar_new_utf8(View(literal.text), true, error.out()); break;
    default: return std::nullopt;
  }
  if (!scalar.value) return std::nullopt;
  error.Check("make Vortex literal", ErrorCode::Internal);
  ExpressionHandle result(vx_expression_literal(scalar.value, error.out()));
  error.Check("make Vortex literal", ErrorCode::Internal);
  return result;
}

Expression Comparison(const BoundExpr& expr, std::span<const Field> columns) {
  std::optional<vx_binary_operator> op;
  switch (expr.op) {
    case Op::Equal: op = VX_OPERATOR_EQ; break;
    case Op::NotEqual: op = VX_OPERATOR_NOT_EQ; break;
    case Op::Less: op = VX_OPERATOR_LT; break;
    case Op::LessEqual: op = VX_OPERATOR_LTE; break;
    default: return std::nullopt;
  }
  if (!expr.left || !expr.right) return std::nullopt;
  // Column op literal, or literal op column with the comparison mirrored.
  const bool column_left = expr.left->op == Op::Column;
  const BoundExpr& column = column_left ? *expr.left : *expr.right;
  const BoundExpr& literal = column_left ? *expr.right : *expr.left;
  if (column.op != Op::Column || column.column >= columns.size()) return std::nullopt;
  if (!column_left) {
    if (*op == VX_OPERATOR_LT) op = VX_OPERATOR_GT;
    else if (*op == VX_OPERATOR_LTE) op = VX_OPERATOR_GTE;
  }
  auto lhs = Column(column, columns);
  auto rhs = Literal(literal, columns[column.column].type);
  if (!lhs || !rhs) return std::nullopt;
  return ExpressionHandle(vx_expression_binary(*op, lhs->get(), rhs->get()));
}

#ifdef QUIXOTE_VORTEX_HAS_LIKE
// Quixote's LIKE has no escape character; Vortex's treats '\' as one.
Expression Like(const BoundExpr& expr, std::span<const Field> columns) {
  if (!expr.left || expr.left->op != Op::Column || expr.left->column >= columns.size()) return std::nullopt;
  if (!columns[expr.left->column].type.is_text()) return std::nullopt;
  if (expr.text.find('\\') != std::string::npos) return std::nullopt;
  std::string pattern;
  const bool wildcards = expr.text.find_first_of("%_") != std::string::npos;
  switch (expr.op) {
    case Op::Like: pattern = expr.text; break;
    case Op::Contains: if (wildcards) return std::nullopt; pattern = "%" + expr.text + "%"; break;
    case Op::StartsWith: if (wildcards) return std::nullopt; pattern = expr.text + "%"; break;
    case Op::EndsWith: if (wildcards) return std::nullopt; pattern = "%" + expr.text; break;
    default: return std::nullopt;
  }
  auto child = Column(*expr.left, columns);
  BoundExpr literal{Op::Literal, Type::Utf8, false};
  literal.text = pattern;
  auto rhs = Literal(literal, Type::Utf8);
  if (!child || !rhs) return std::nullopt;
  return ExpressionHandle(vx_expression_like(child->get(), rhs->get(), false, false));
}
#endif

Expression Translate(const BoundExpr& expr, std::span<const Field> columns) {
  switch (expr.op) {
    case Op::And: {
      if (!expr.left || !expr.right) return std::nullopt;
      auto left = Translate(*expr.left, columns), right = Translate(*expr.right, columns);
      if (!left || !right) return std::nullopt;
      const vx_expression* both[] = {left->get(), right->get()};
      return ExpressionHandle(vx_expression_and(both, 2));
    }
    case Op::Equal: case Op::NotEqual: case Op::Less: case Op::LessEqual:
      return Comparison(expr, columns);
#ifdef QUIXOTE_VORTEX_HAS_LIKE
    case Op::Like: case Op::Contains: case Op::StartsWith: case Op::EndsWith:
      return Like(expr, columns);
#endif
    default:
      return std::nullopt;
  }
}
}  // namespace

std::optional<ExpressionHandle> TranslatePredicates(std::span<const std::shared_ptr<const BoundExpr>> predicates,
                                                    std::span<const Field> columns) {
  if (predicates.empty()) return std::nullopt;
  std::vector<ExpressionHandle> parts;
  for (const auto& predicate : predicates) {
    auto part = Translate(*predicate, columns);
    if (!part) return std::nullopt;
    parts.push_back(std::move(*part));
  }
  if (parts.size() == 1) return std::move(parts[0]);
  std::vector<const vx_expression*> raw;
  for (const auto& part : parts) raw.push_back(part.get());
  return ExpressionHandle(vx_expression_and(raw.data(), raw.size()));
}
}  // namespace quixote::detail::vortex
