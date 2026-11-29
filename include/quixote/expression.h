// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include "quixote/batch.h"

namespace quixote {
namespace detail { struct ExprNode; struct ExprAccess; }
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
  Expr Sum() const;
  Expr Count() const;
  Expr Alias(std::string name) const;
 private:
  friend struct detail::ExprAccess;
  explicit Expr(std::shared_ptr<const detail::ExprNode> node);
  std::shared_ptr<const detail::ExprNode> node_;
};
QUIXOTE_EXPORT Expr Col(std::string name);
QUIXOTE_EXPORT Expr Lit(int64_t value);
QUIXOTE_EXPORT Expr Lit(double value);
QUIXOTE_EXPORT Expr LitUtf8(std::string_view value);
QUIXOTE_EXPORT Expr Lit(bool value);
QUIXOTE_EXPORT Expr Lit(std::chrono::sys_days value);
QUIXOTE_EXPORT Expr LitDecimal(std::string_view value);
QUIXOTE_EXPORT Expr CountRows();
}  // namespace quixote
