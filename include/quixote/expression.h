// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include "quixote/batch.h"

namespace quixote {
namespace detail { struct ExprNode; struct ExprAccess; }
// std::monostate denotes SQL NULL in a membership list.
struct BinaryValue { std::string bytes; };
struct TimestampValue { int64_t micros; bool utc = false; };
using InValue = std::variant<std::monostate, int64_t, std::string, BinaryValue, TimestampValue>;
class QUIXOTE_EXPORT Expr {
 public:
  Expr Add(Expr other) const;
  Expr Subtract(Expr other) const;
  Expr Divide(Expr other) const;
  Expr Negate() const;
  Expr Cast(Type type) const;
  Expr Min() const;
  Expr Max() const;
  Expr Avg() const;
  Expr Greater(Expr other) const;
  Expr GreaterEqual(Expr other) const;
  Expr Multiply(Expr other) const;
  Expr Less(Expr other) const;
  Expr LessEqual(Expr other) const;
  Expr Equal(Expr other) const;
  Expr NotEqual(Expr other) const;
  Expr And(Expr other) const;
  Expr Or(Expr other) const;
  Expr Not() const;
  Expr IsNull() const;
  Expr IsNotNull() const;
  Expr Year() const;
  Expr Abs() const;
  Expr Floor() const;
  Expr Ceil() const;
  Expr Round(int32_t digits = 0) const;
  Expr Hour() const;
  Expr Minute() const;
  Expr Second() const;
  Expr DateTrunc(std::string unit) const;
  Expr Month() const;
  Expr Day() const;
  Expr DateAddDays(Expr days) const;
  Expr DateDiffDays(Expr start) const;
  Expr Length() const;
  Expr ByteLength() const;
  Expr Lower() const;
  Expr Upper() const;
  Expr Trim() const;
  Expr LTrim() const;
  Expr RTrim() const;
  Expr Concat(Expr other) const;
  Expr IsIn(std::vector<InValue> values) const;
  Expr StartsWith(std::string prefix) const;
  Expr EndsWith(std::string suffix) const;
  Expr Contains(std::string needle) const;
  Expr Like(std::string pattern) const;
  Expr Substr(int64_t start_1based, int64_t length) const;
  Expr Sum() const;
  Expr Count() const;
  Expr CountDistinct() const;
  Expr Lag(int64_t offset = 1, std::optional<Expr> fallback = {}) const;
  Expr Lead(int64_t offset = 1, std::optional<Expr> fallback = {}) const;
  Expr Alias(std::string name) const;
 private:
  friend QUIXOTE_EXPORT Expr IfElse(Expr, Expr, Expr);
  friend QUIXOTE_EXPORT Expr Coalesce(std::vector<Expr>);
  friend struct detail::ExprAccess;
  explicit Expr(std::shared_ptr<const detail::ExprNode> node);
  std::shared_ptr<const detail::ExprNode> node_;
};
QUIXOTE_EXPORT Expr Col(std::string name);
QUIXOTE_EXPORT Expr Lit(int64_t value);
QUIXOTE_EXPORT Expr Lit(double value);
QUIXOTE_EXPORT Expr LitFloat32(float value);
QUIXOTE_EXPORT Expr LitBinary(std::string_view bytes);
QUIXOTE_EXPORT Expr LitTimestamp(TimestampValue value);
QUIXOTE_EXPORT Expr LitUtf8(std::string_view value);
QUIXOTE_EXPORT Expr Lit(bool value);
QUIXOTE_EXPORT Expr Lit(std::chrono::sys_days value);
QUIXOTE_EXPORT Expr LitDecimal(std::string_view value);
QUIXOTE_EXPORT Expr IfElse(Expr condition, Expr then_expr, Expr else_expr);
QUIXOTE_EXPORT Expr CountRows();
QUIXOTE_EXPORT Expr Coalesce(std::vector<Expr> expressions);
QUIXOTE_EXPORT Expr RowNumber();
QUIXOTE_EXPORT Expr Rank();
QUIXOTE_EXPORT Expr DenseRank();
}  // namespace quixote
