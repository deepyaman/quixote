// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <optional>
#include "quixote/batch.h"
#include "quixote/expression.h"
#include "quixote/query.h"
#include "decimal.h"

namespace quixote::detail {
enum class Op { Column, Literal, Add, Multiply, Less, Equal, Sum, Count, CountRows, Alias, LessEqual,
                Divide, Negate, Cast, Avg, Min, Max, Subtract, NotEqual, And, Or, Not, IsNull, IsNotNull,
                IfElse, Coalesce, ProbePredicate, ProbeValue, Year, Month, Day, DateAddDays, DateDiffDays, IsIn, StartsWith, EndsWith, Contains, Like, Substr,
                Length, ByteLength, Lower, Upper, Trim, LTrim, RTrim, Concat, TypedNull, RowNumber, Rank, DenseRank, Lag, Lead };

inline bool OwnsStringBytes(Op op) {
  return op == Op::Lower || op == Op::Upper || op == Op::Concat;
}
struct InList {
  std::optional<Type> element_type;
  std::vector<int64_t> integers;
  std::vector<std::string> strings;
  bool has_null = false;
};
struct ExprNode {
  Op op;
  std::string name;
  int64_t value = 0;
  Type type = Type::Int64;
  std::shared_ptr<const ExprNode> left, right;
  Int128 decimal = 0;
  std::shared_ptr<const ExprNode> otherwise;
  std::shared_ptr<const InList> membership;
  int64_t length = 0;
};
struct ExprAccess {
  static Expr Make(ExprNode node) { return Expr(std::make_shared<ExprNode>(std::move(node))); }
  static Expr Coalesce(const Expr& first, const Expr& next, Type type) {
    return Make({Op::Coalesce, {}, 0, type, first.node_, next.node_});
  }
  // References in the predicate read the nearest enclosing probe value.
  static Expr ProbeValue() { return Make({Op::ProbeValue, {}}); }
  static Expr ProbePredicate(const Expr& value, const Expr& predicate) {
    return Make({Op::ProbePredicate, {}, 0, Type::Boolean, value.node_, predicate.node_});
  }
  static const ExprNode& Get(const Expr& expr) { return *expr.node_; }
};
struct BoundExpr {
  Op op;
  Type type;
  bool nullable;
  std::size_t column = 0;
  int64_t value = 0;
  std::shared_ptr<const BoundExpr> left, right;
  Int128 decimal = 0;
  std::string text;
  std::shared_ptr<const BoundExpr> otherwise;
  std::shared_ptr<const InList> membership;
  int64_t length = 0;
};
struct WindowPlan;
struct BoundPlan {
  Schema schema;
  std::vector<std::shared_ptr<const BoundExpr>> values, predicates;
  bool aggregate = false;
  std::vector<std::shared_ptr<const BoundExpr>> keys;
  std::shared_ptr<const BoundPlan> upstream;
  std::optional<uint64_t> row_limit;
  struct OrderKey { std::size_t column; bool descending, nulls_first; };
  std::vector<OrderKey> order;
  std::shared_ptr<const WindowPlan> window;
};
BoundPlan BindInput(const Schema& schema);
BoundPlan BindFilter(const BoundPlan& input, const Expr& predicate);
BoundPlan BindSelect(const BoundPlan& input, const std::vector<Expr>& expressions);
BoundPlan BindLimit(const BoundPlan& input, uint64_t rows);
BoundPlan BindSort(const BoundPlan& input, const std::vector<SortKey>& keys);
BoundPlan BindWindow(const BoundPlan&, const std::vector<std::string>& partitions,
                     const std::vector<SortKey>& order, const std::vector<Expr>& expressions);
BoundPlan BindGroupBy(const BoundPlan&, const std::vector<Expr>& keys,
                      const std::vector<Expr>& aggregates);
struct ScanProjection {
  bool filtering;
  std::vector<std::size_t> filters, outputs;
  bool preserve_storage = false;
  std::span<const std::shared_ptr<const BoundExpr>> predicates{};
};
// Predicates and values are remapped to their respective input column lists.
ScanProjection PruneInput(BoundPlan& plan);

}  // namespace quixote::detail
