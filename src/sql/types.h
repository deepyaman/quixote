// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "quixote/batch.h"
#include "quixote/expression.h"
#include "sql/ast.h"

namespace quixote::sql {

Type ParseSqlType(const ExprAst& cast_node);
std::chrono::sys_days ParseIsoDate(std::string_view text, Position pos);
TimestampValue ParseIsoTimestamp(std::string_view text, Position pos);
double ParseSqlDouble(const std::string& text, Position pos);
int64_t ParseSqlInt64(std::string_view text, Position pos);

std::chrono::sys_days AddIntervalToDate(std::chrono::sys_days date, int64_t value, std::string_view unit, Position pos);
TimestampValue AddIntervalToTimestamp(TimestampValue ts, int64_t value, std::string_view unit, Position pos);

// Unifies two SQL types for binary operations, CASE arms, COALESCE, and set operations.
Type CommonSqlType(Type a, Type b, Position pos);
// Exact decimal type for an integer operand (e.g. Int32 -> Decimal128(10, 0)); nullopt otherwise.
std::optional<Type> IntegerAsDecimal(Type t);
// True unless a and b are decimal/integer types whose common decimal needs over 38 digits.
bool DecimalCommonFits(Type a, Type b);

// Casts an expression to target type, handling SQL literal conversions (e.g. '1998-09-02' -> Date32).
Expr SqlCast(Expr expr, Type source_type, Type target_type, Position pos, const ExprAst* literal_ast = nullptr);

// Evaluates a constant expression to a literal (or nullopt if NULL) using Quixote kernels.
std::optional<Expr> FoldConstant(const Session& session, Expr expr, Type target_type);

// Converts a BoundParam to a Quixote Expr literal.
Expr ParamToExpr(const BoundParam& param);

}  // namespace quixote::sql
