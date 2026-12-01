// SPDX-License-Identifier: Apache-2.0
#include "sql_planner.h"
#include "expression.h"
#include "kernels_ext.h"
#include "shared_subplan.h"
#include "quixote/error.h"
#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <concepts>
#include <cstdlib>
#include <limits>
#include <locale.h>
#include <new>
#include <set>
#ifdef __APPLE__
#include <xlocale.h>
#endif

namespace quixote::sql {
namespace {
using E = Expression;
struct Column {
  std::string table, name, physical;
  Type type;
};
using Scope = std::vector<Column>;
struct Relation {
  Query query;
  Scope columns;
};
bool Matches(const E& e, const Column& c) {
  if (!e.physical.empty()) return e.physical == c.physical;
  return Fold(e.text) == Fold(c.name) &&
         (e.qualifier.empty() || Fold(e.qualifier) == Fold(c.table));
}
const Column* Find(const Scope& scope, const E& e) {
  const Column* found = nullptr;
  for (const auto& c : scope)
    if (Matches(e, c)) {
      if (found) Fail(e.pos, "ambiguous column " + e.text);
      found = &c;
    }
  return found;
}
const Column& Resolve(const Scope& scope, const E& e) {
  if (auto col = Find(scope, e)) return *col;
  Fail(e.pos, "unknown column " + (e.qualifier.empty() ? "" : e.qualifier + ".") + e.text);
}
template <std::integral T>
T Number(std::string_view s, Position pos) {
  T n{};
  auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), n);
  if (ec != std::errc{} || end != s.data() + s.size())
    Fail(pos, "invalid number " + std::string(s));
  return n;
}
double ParseDouble(const std::string& text, Position pos) {
  locale_t locale = newlocale(LC_NUMERIC_MASK, "C", nullptr);
  if (!locale) throw std::bad_alloc();
  char* end;
  errno = 0;
  const double value = strtod_l(text.c_str(), &end, locale);
  const bool range_error = errno == ERANGE;
  freelocale(locale);
  // strtod_l may also set ERANGE for a representable subnormal.
  if (end == text.c_str() || end != text.c_str() + text.size() || !std::isfinite(value) ||
      (range_error && (value == 0 || std::abs(value) == std::numeric_limits<double>::max())))
    Fail(pos, "invalid number " + text);
  return value;
}
int64_t Integer(const E& e) {
  if (e.kind == Kind::Unary && e.text == "-" && e.args[0].kind == Kind::Number)
    return Number<int64_t>("-" + e.args[0].text, e.pos);
  if (e.kind != Kind::Number) Fail(e.pos, "expected integer literal");
  return Number<int64_t>(e.text, e.pos);
}
Expr IntegerLiteral(int64_t n) {
  return detail::ExprAccess::Make(
      {detail::Op::Literal, {}, n, n >= INT32_MIN && n <= INT32_MAX ? Type::Int32 : Type::Int64});
}
Expr Date(const E& e) {
  using namespace std::chrono;
  const std::string_view s = e.text;
  if (s.size() != 10 || s[4] != '-' || s[7] != '-') Fail(e.pos, "expected YYYY-MM-DD");
  auto ymd = year{Number<int>(s.substr(0, 4), e.pos)} / Number<unsigned>(s.substr(5, 2), e.pos) /
             Number<unsigned>(s.substr(8, 2), e.pos);
  if (!ymd.ok()) Fail(e.pos, "invalid calendar date");
  return Lit(sys_days(ymd));
}
void Arity(const E& e, size_t min, size_t max) {
  if (e.args.size() < min || e.args.size() > max)
    Fail(e.pos, "invalid argument count for " + e.text);
}
Type CastType(const E& e) {
  if (e.text == "decimal" || e.text == "numeric") {
    Arity(e, 1, 3);
    auto p = e.args.size() > 1 ? Integer(e.args[1]) : 18;
    auto s = e.args.size() > 2 ? Integer(e.args[2]) : (e.args.size() == 1 ? 3 : 0);
    if (p < 1 || p > 38 || s < 0 || s > p) Fail(e.pos, "invalid decimal precision or scale");
    return Type::Decimal128(p, s);
  }
  Arity(e, 1, 1);
  if (e.text == "int" || e.text == "integer" || e.text == "int32") return Type::Int32;
  if (e.text == "bigint" || e.text == "int64") return Type::Int64;
  if (e.text == "double" || e.text == "float64") return Type::Float64;
  if (e.text == "date") return Type::Date32;
  if (e.text == "boolean" || e.text == "bool") return Type::Boolean;
  if (e.text == "varchar" || e.text == "text") return Type::Utf8;
  Fail(e.pos, "unknown type " + e.text);
}
Type CommonType(Type left, Type right, Position pos) {
  if (left == right) return left;
  auto precision = [](Type t) {
    if (t == Type::Int32) return 10;
    if (t == Type::Int64) return 19;
    if (t == Type::Float64) return 53;
    return t.precision();
  };
  if (!precision(left) || !precision(right)) Fail(pos, "incompatible operand types");
  if (left == Type::Float64 || right == Type::Float64) return Type::Float64;
  if (left.id() != TypeId::Decimal128 && right.id() != TypeId::Decimal128) return Type::Int64;
  int scale = std::max(left.scale(), right.scale());
  int digits = std::max(precision(left) - left.scale(), precision(right) - right.scale()) + scale;
  if (digits > 38) Fail(pos, "common decimal type exceeds 38 digits");
  return Type::Decimal128(digits, scale);
}
bool Aggregate(const E& e) {
  return e.kind == Kind::Call && !e.window &&
         (e.text == "sum" || e.text == "avg" || e.text == "min" || e.text == "max" ||
          e.text == "count");
}
// Only result arms participate in type inference. The predicates still have to
// bind and execute, even when every possible result is an untyped NULL.
bool UntypedNull(const E& e) {
  if (e.kind == Kind::Null) return true;
  if (e.kind == Kind::Case) {
    for (size_t i = 1; i < e.args.size(); i += 2)
      if (!UntypedNull(e.args[i])) return false;
    return UntypedNull(e.args.back());
  }
  return e.kind == Kind::Call && !e.window && e.text == "coalesce" &&
         std::ranges::all_of(e.args, UntypedNull);
}
bool Same(const Scope& scope, const E& a, const E& b) {
  if (a.kind != b.kind || bool(a.window) != bool(b.window) || a.args.size() != b.args.size())
    return false;
  if (a.kind == Kind::Column) return &Resolve(scope, a) == &Resolve(scope, b);
  if (a.text != b.text) return false;
  for (size_t i = 0; i < a.args.size(); ++i)
    if (!Same(scope, a.args[i], b.args[i])) return false;
  if (a.window) {
    auto same_key = [&](const E& x, const E& y) { return Same(scope, x, y); };
    auto same_order = [&](const Order& x, const Order& y) {
      return x.descending == y.descending && x.nulls_first == y.nulls_first && same_key(x.expr, y.expr);
    };
    return std::ranges::equal(a.window->partition, b.window->partition, same_key) &&
           std::ranges::equal(a.window->order, b.window->order, same_order);
  }
  return true;
}
struct Replacement {
  const E* expr;
  std::string name;
};
struct Value {
  Expr expr;
  Type type;
};

Expr Null(Type type) {
  // Kernel expressions carry a left input for each scalar operator.
  auto seed = Lit(false);
  return detail::ExprAccess::Make(
      {detail::Op::TypedNull,
       {},
       0,
       type,
       std::make_shared<detail::ExprNode>(detail::ExprAccess::Get(seed))});
}
Expr SqlCast(Expr value, Type type) {
  auto node = detail::ExprAccess::Get(value.Cast(type));
  node.value = 1;  // SQL rounds numeric casts when reducing scale.
  return detail::ExprAccess::Make(std::move(node));
}

std::optional<Expr> NavigationLiteral(Expr expr, Type type, const Session& session) {
  const auto& node = detail::ExprAccess::Get(expr);
  if (node.op == detail::Op::TypedNull) return {};
  if (node.op == detail::Op::Literal && node.type == type) return expr;

  // Fold one constant row using the execution kernels, including SQL cast rounding.
  // Planning has its own bounded scratch and does not open a source or reserve workers.
  auto plan = detail::BindSelect(detail::BindInput({}), {SqlCast(std::move(expr), type)});
  auto limit = detail::RuntimeAccess::MemoryLimit(detail::RuntimeAccess::Bind(session), {});
  auto budget = std::make_shared<detail::QueryBudget>(std::make_shared<detail::MemoryLedger>(), limit);
  detail::BudgetResource resource(budget);
  detail::KernelScratch scratch(&resource);
  auto batch = detail::Project(budget, &resource, scratch, plan, {}, 0, 1, {});
  auto value = detail::ColumnVector(type, detail::Columns(batch).front());
  if (value.validity && !(value.validity[0] & 1)) return {};
  detail::ExprNode literal{detail::Op::Literal, {}, 0, type};
  if (type.has_byte_offsets()) literal.name = *detail::ReadString(value, 0);
  else if (type.id() == TypeId::Decimal128) literal.decimal = detail::ReadLane(value, 0);
  else literal.value = static_cast<int64_t>(detail::ReadLane(value, 0));
  return detail::ExprAccess::Make(std::move(literal));
}
class Binder {
 public:
  Binder(const Scope& scope, const Schema& schema, const std::vector<Replacement>& replacements,
         bool grouped = false)
      : scope_(scope), input_(detail::BindInput(schema)), replacements_(replacements), grouped_(grouped) {}
  Expr Bind(const E& e, Type null_type = Type::Int32) const {
    // An untyped NULL takes its type from each use, even when it is also a group key.
    if (e.kind != Kind::Null)
      for (auto& r : replacements_)
        if (&e == r.expr || Same(scope_, e, *r.expr)) {
          // A grouping key has already evaluated its conditions.
          return UntypedNull(e) ? Null(null_type) : Col(r.name);
        }
    if (e.window) Fail(e.pos, "window function is not allowed here");
    switch (e.kind) {
      case Kind::Column: {
        const auto& col = Resolve(scope_, e);
        if (grouped_) Fail(e.pos, "column " + col.name + " must appear in GROUP BY or an aggregate");
        return Col(col.physical);
      }
      case Kind::Star:
        Fail(e.pos, "unexpected *");
      case Kind::Number:
        if (e.text.find_first_of("eE") != std::string::npos)
          return Lit(ParseDouble(e.text, e.pos));
        if (e.text.find('.') != std::string::npos) return LitDecimal(e.text);
        return IntegerLiteral(Integer(e));
      case Kind::String:
        return LitUtf8(e.text);
      case Kind::Null:
        return Null(null_type);
      case Kind::Date:
        return Date(e);
      case Kind::Boolean:
        return Lit(e.text == "true");
      case Kind::Cast: {
        auto type = CastType(e);
        if (type == Type::Date32 && e.args[0].kind == Kind::String) return Date(e.args[0]);
        return SqlCast(Bind(e.args[0], type), type);
      }
      case Kind::Case: {
        std::vector<const E*> arms;
        for (size_t i = 1; i < e.args.size(); i += 2) arms.push_back(&e.args[i]);
        arms.push_back(&e.args.back());
        auto values = BindCommon(arms, null_type);
        auto result = values.back().expr;
        for (size_t i = values.size() - 1; i > 0; --i)
          result = IfElse(Bind(e.args[2 * (i - 1)], Type::Boolean), values[i - 1].expr, result);
        return result;
      }
      case Kind::Unary: {
        if (e.text == "-" && e.args[0].kind == Kind::Number &&
            e.args[0].text.find_first_of(".Ee") == std::string::npos)
          return IntegerLiteral(Integer(e));
        auto x = Bind(e.args[0], e.text == "not" ? Type::Boolean : null_type);
        if (e.text == "not") return x.Not();
        if (e.text == "is null") return x.IsNull();
        if (e.text == "is not null") return x.IsNotNull();
        return e.text == "-" ? x.Negate() : x;
      }
      case Kind::Call:
        return Function(e, nullptr, null_type);
      case Kind::Binary:
        return Binary(e);
    }
    Fail(e.pos, "invalid expression");
  }
  Value Get(const E& e, Type null_type = Type::Int32) const {
    auto expr = Bind(e, null_type);
    // COALESCE already bound its operands to determine their common type.
    const auto& node = detail::ExprAccess::Get(expr);
    if (node.op == detail::Op::Coalesce) return {expr, node.type};
    try {
      auto field = detail::BindSelect(input_, {expr}).schema.fields.front();
      return {std::move(expr), field.type};
    } catch (const EngineError& error) {
      Fail(e.pos, error.what());
    }
  }
  Expr Function(const E& e, const Session* window = nullptr, Type null_type = Type::Int32) const {
    const auto& f = e.text;
    if (window && (f == "row_number" || f == "rank" || f == "dense_rank")) {
      Arity(e, 0, 0);
      return f == "rank" ? Rank() : f == "row_number" ? RowNumber() : DenseRank();
    }
    if (window && (f == "lag" || f == "lead")) {
      Arity(e, 1, 3);
      auto offset = e.args.size() > 1 ? Integer(e.args[1]) : 1;
      auto value = Get(e.args[0]);
      std::optional<Expr> fallback;
      if (e.args.size() == 3)
        fallback = NavigationLiteral(Binder({}, {}, {}).Bind(e.args[2], value.type), value.type, *window);
      return f == "lag" ? value.expr.Lag(offset, fallback) : value.expr.Lead(offset, fallback);
    }
    if (f == "sum" || f == "count" || f == "avg" || f == "min" || f == "max") {
      Arity(e, 1, 1);
      if (f == "count" && e.args[0].kind == Kind::Star && e.args[0].qualifier.empty())
        return CountRows();
      if (f == "sum") {
        auto value = Get(e.args[0]);
        if (!window && (value.type == Type::Int32 || value.type == Type::Int64))
          return value.expr.Cast(Type::Decimal128(38, 0)).Sum();
        return value.expr.Sum();
      }
      auto x = Bind(e.args[0]);
      if (f == "count") return x.Count();
      if (f == "avg") return x.Avg();
      if (f == "min") return x.Min();
      return x.Max();
    }
    if (window) Fail(e.pos, "unknown window function " + f);
    if (f == "concat") {
      Arity(e, 1, 64);
      auto result = LitUtf8("");
      for (const auto& a : e.args)
        result = result.Concat(detail::ExprAccess::Coalesce(Bind(a, Type::Utf8), LitUtf8(""), Type::Utf8));
      return result;
    }
    if (f == "coalesce") {
      std::vector<const E*> args;
      for (const auto& a : e.args) args.push_back(&a);
      auto values = BindCommon(args, null_type);
      auto result = values.back().expr;
      for (size_t i = values.size() - 1; i > 0; --i)
        result = detail::ExprAccess::Coalesce(values[i - 1].expr, result, values[i - 1].type);
      return result;
    }
    if (f == "date_add_days" || f == "date_diff_days") {
      Arity(e, 2, 2);
      auto x = Bind(e.args[0], Type::Date32);
      auto y = Bind(e.args[1], f == "date_add_days" ? Type::Int32 : Type::Date32);
      return f == "date_add_days" ? x.DateAddDays(y) : x.DateDiffDays(y);
    }
    if (f == "starts_with" || f == "ends_with" || f == "contains") {
      Arity(e, 2, 2);
      auto x = Bind(e.args[0], Type::Utf8);
      if (IsNullPattern(e.args[1])) return NullPattern(x);
      if (e.args[1].kind != Kind::String) Fail(e.pos, "expected literal string pattern");
      auto& pattern = e.args[1].text;
      return f == "contains"      ? x.Contains(pattern)
             : f == "starts_with" ? x.StartsWith(pattern)
                                  : x.EndsWith(pattern);
    }
    if (f == "substring" || f == "substr") {
      Arity(e, 2, 3);
      auto x = Bind(e.args[0], Type::Utf8);
      bool null_start = e.args[1].kind == Kind::Null;
      bool null_length = e.args.size() == 3 && e.args[2].kind == Kind::Null;
      auto start = null_start ? 1 : Integer(e.args[1]);
      auto length = e.args.size() == 2 || null_length ? INT32_MAX : Integer(e.args[2]);
      if (null_start || null_length) {
        detail::BindSelect(input_, {x.Substr(start, length)});
        return Null(Type::Utf8);
      }
      return x.Substr(start, length);
    }
    Arity(e, 1, 1);
    bool date_part = f == "year" || f == "month" || f == "day";
    auto x = Bind(e.args[0], date_part ? Type::Date32 : Type::Utf8);
    if (f == "year") return x.Year();
    if (f == "month") return x.Month().Cast(Type::Int64);
    if (f == "day") return x.Day().Cast(Type::Int64);
    if (f == "char_length" || f == "length") return x.Length();
    if (f == "octet_length" || f == "byte_length") return x.ByteLength();
    if (f == "upper") return x.Upper();
    if (f == "lower") return x.Lower();
    if (f == "trim") return x.Trim();
    if (f == "ltrim") return x.LTrim();
    if (f == "rtrim") return x.RTrim();
    Fail(e.pos, "unknown function " + f);
  }

 private:
  std::vector<Value> BindCommon(const std::vector<const E*>& args, Type fallback) const {
    std::optional<Type> common;
    std::vector<std::optional<Value>> inferred;
    for (const auto* arg : args) {
      if (UntypedNull(*arg)) {
        inferred.emplace_back();
      } else {
        auto value = Get(*arg);
        common = common ? CommonType(*common, value.type, arg->pos) : value.type;
        inferred.emplace_back(std::move(value));
      }
    }
    const Type type = common.value_or(fallback);
    std::vector<Value> values;
    for (size_t i = 0; i < args.size(); ++i)
      values.push_back({inferred[i] ? inferred[i]->expr.Cast(type) : Bind(*args[i], type), type});
    return values;
  }
  static bool IsNullPattern(const E& e) {
    return e.kind == Kind::Null ||
           (e.kind == Kind::Cast && e.args[0].kind == Kind::Null && CastType(e) == Type::Utf8);
  }
  Expr NullPattern(const Expr& value) const {
    // Pattern kernels take a literal. Validate the other operand before folding NULL.
    detail::BindSelect(input_, {value.Like("")});
    return Null(Type::Boolean);
  }
  Expr BooleanIn(const E& e, const Expr& probe) const {
    auto combine = [](const Expr& left, const Expr& right, Type type) {
      return detail::ExprAccess::Make({detail::Op::IsIn, {}, 0, type,
          std::make_shared<detail::ExprNode>(detail::ExprAccess::Get(left)),
          std::make_shared<detail::ExprNode>(detail::ExprAccess::Get(right))});
    };
    // A Boolean list needs just three bits per row: false, true, and NULL.
    // Fold constants here and union row-dependent candidates in a balanced tree.
    int64_t literals = 0;
    std::vector<Expr> candidates;
    for (size_t i = 1; i < e.args.size(); ++i) {
      const auto& item = e.args[i];
      if (item.kind == Kind::Boolean) literals |= item.text == "true" ? 2 : 1;
      else if (item.kind == Kind::Null) literals |= 4;
      else {
        auto value = Get(item, Type::Boolean);
        if (value.type != Type::Boolean) Fail(item.pos, "expression operand types do not match");
        candidates.push_back(std::move(value.expr));
      }
    }
    if (candidates.empty()) {
      auto list = std::make_shared<detail::InList>();
      list->element_type = Type::Boolean;
      if (literals & 1) list->integers.push_back(0);
      if (literals & 2) list->integers.push_back(1);
      list->has_null = (literals & 4) != 0;
      detail::ExprNode node{detail::Op::IsIn, {}, 0, Type::Boolean,
                            std::make_shared<detail::ExprNode>(detail::ExprAccess::Get(probe))};
      node.membership = std::move(list);
      return detail::ExprAccess::Make(std::move(node));
    }
    if (literals) candidates.push_back(Lit(literals));
    while (candidates.size() > 1) {
      std::vector<Expr> pairs;
      for (size_t i = 0; i < candidates.size(); i += 2)
        pairs.push_back(i + 1 == candidates.size() ? candidates[i]
            : combine(candidates[i], candidates[i + 1], Type::Int64));
      candidates = std::move(pairs);
    }
    if (!literals && e.args.size() == 2) return probe.Equal(candidates.front());
    return combine(probe, candidates.front(), Type::Boolean);
  }
  Expr Binary(const E& e) const {
    auto& op = e.text;
    const E &a = e.args[0], &b = e.args[1];
    if (op == "and" || op == "or") {
      auto x = Bind(a, Type::Boolean), y = Bind(b, Type::Boolean);
      return op == "and" ? x.And(y) : x.Or(y);
    }
    if (op == "||") return Bind(a, Type::Utf8).Concat(Bind(b, Type::Utf8));
    if (op == "like") {
      auto x = Bind(a, Type::Utf8);
      if (IsNullPattern(b)) return NullPattern(x);
      if (b.kind != Kind::String) Fail(b.pos, "expected literal LIKE pattern");
      return x.Like(b.text);
    }
    // A NULL result on the left takes its type from a concrete operand on the
    // right. Keep that operand's expression so it binds only once.
    size_t first_typed = 1;
    std::optional<Value> hint;
    if (UntypedNull(a)) {
      while (first_typed < e.args.size() && UntypedNull(e.args[first_typed])) ++first_typed;
      if (first_typed < e.args.size()) hint = Get(e.args[first_typed]);
    }
    auto x = Get(a, hint ? hint->type : Type::Int32);
    auto operand = [&](size_t i) {
      return hint && i == first_typed ? *hint : Get(e.args[i], x.type);
    };
    if (op == "in") {
      if (!hint && x.type == Type::Boolean) return BooleanIn(e, x.expr);
      std::vector<InValue> values;
      for (size_t i = 1; i < e.args.size(); ++i) {
        const auto& item = e.args[i];
        if (item.kind == Kind::String && x.type == Type::Utf8)
          values.emplace_back(item.text);
        else if (item.kind == Kind::Null)
          values.emplace_back(std::monostate{});
        else if ((x.type == Type::Int32 || x.type == Type::Int64) &&
                 item.kind == Kind::Number && item.text.find_first_of(".eE") == std::string::npos)
          values.emplace_back(Integer(item));
        else
          break;
      }
      if (values.size() == e.args.size() - 1 &&
          (x.type == Type::Utf8 || x.type == Type::Int32 || x.type == Type::Int64))
        return x.expr.IsIn(std::move(values));
      std::vector<Expr> predicates;
      for (size_t i = 1; i < e.args.size(); ++i) {
        Value lhs{detail::ExprAccess::ProbeValue(), x.type};
        auto rhs = operand(i);
        Coerce(lhs, rhs, a, e.args[i]);
        predicates.push_back(lhs.expr.Equal(rhs.expr));
      }
      while (predicates.size() > 1) {
        std::vector<Expr> pairs;
        for (size_t i = 0; i < predicates.size(); i += 2)
          pairs.push_back(i + 1 == predicates.size() ? predicates[i]
                                                     : predicates[i].Or(predicates[i + 1]));
        predicates = std::move(pairs);
      }
      return detail::ExprAccess::ProbePredicate(x.expr, predicates.front());
    }
    auto y = operand(1);
    if (op == "between") {
      Value lower{detail::ExprAccess::ProbeValue(), x.type}, upper = lower;
      auto z = operand(2);
      Coerce(lower, y, a, b);
      Coerce(upper, z, a, e.args[2]);
      return detail::ExprAccess::ProbePredicate(
          x.expr, lower.expr.GreaterEqual(y.expr).And(upper.expr.LessEqual(z.expr)));
    }
    Coerce(x, y, a, b);
    if (op == "+") return x.expr.Add(y.expr);
    if (op == "-") return x.expr.Subtract(y.expr);
    if (op == "*") return x.expr.Multiply(y.expr);
    if (op == "/") return x.expr.Divide(y.expr);
    if (op == "=") return x.expr.Equal(y.expr);
    if (op == "!=" || op == "<>") return x.expr.NotEqual(y.expr);
    if (op == ">") return x.expr.Greater(y.expr);
    if (op == ">=") return x.expr.GreaterEqual(y.expr);
    if (op == "<") return x.expr.Less(y.expr);
    return x.expr.LessEqual(y.expr);
  }
  static void Coerce(Value& x, Value& y, const E& a, const E& b) {
    if (a.kind == Kind::Null) x = {Null(y.type), y.type};
    if (b.kind == Kind::Null) y = {Null(x.type), x.type};
    if (x.type == y.type) return;
    auto promote = [](Value& v, const Value& other, const E& node) {
      if (v.type != Type::Int32 && v.type != Type::Int64 && v.type.id() != TypeId::Decimal128)
        return;
      if (other.type == Type::Float64 || (v.type == Type::Int32 && other.type == Type::Int64))
        v = {v.expr.Cast(other.type), other.type};
      else if (other.type.id() == TypeId::Decimal128 && v.type.id() != TypeId::Decimal128) {
        if (node.kind == Kind::Number)
          v.expr = LitDecimal(node.text);
        else
          v.expr = v.expr.Cast(Type::Decimal128(v.type == Type::Int32 ? 10 : 19, 0));
      }
    };
    promote(x, y, a);
    promote(y, x, b);
  }
  const Scope& scope_;
  detail::BoundPlan input_;
  const std::vector<Replacement>& replacements_;
  bool grouped_;
};

void SplitAnd(const E& e, std::vector<const E*>& terms) {
  if (e.kind == Kind::Binary && e.text == "and") {
    SplitAnd(e.args[0], terms);
    SplitAnd(e.args[1], terms);
  } else
    terms.push_back(&e);
}
template <class Visitor>
void Walk(const E& e, const Visitor& visit) {
  if (!visit(e)) return;
  for (const auto& arg : e.args) Walk(arg, visit);
  if (e.window) {
    for (auto& p : e.window->partition) Walk(p, visit);
    for (auto& o : e.window->order) Walk(o.expr, visit);
  }
}
// Only equalities required by both arms of OR can restrict a join.
using KeyPair = std::pair<std::string, std::string>;
std::set<KeyPair> JoinKeys(const E& e, const Scope& left, const Scope& right) {
  if (e.kind != Kind::Binary) return {};
  if (e.text == "and" || e.text == "or") {
    auto a = JoinKeys(e.args[0], left, right);
    auto b = JoinKeys(e.args[1], left, right);
    if (e.text == "and")
      a.merge(b);
    else
      std::erase_if(a, [&](const auto& key) { return !b.contains(key); });
    return a;
  }
  if (e.text != "=" || e.args[0].kind != Kind::Column || e.args[1].kind != Kind::Column) return {};
  const E* x = &e.args[0];
  const E* y = &e.args[1];
  if (Find(right, *x)) std::swap(x, y);
  auto a = Find(left, *x);
  auto b = Find(right, *y);
  if (!a || !b) return {};
  if (Find(right, *x) || Find(left, *y)) Fail(e.pos, "ambiguous join column");
  return {{a->physical, b->physical}};
}
const std::vector<Replacement> none;
struct Planner {
  const Session& session;
  const TableLookup& lookup;
  SqlCatalog loaded;
  size_t next = 0;
  std::string Fresh() { return "__sql_" + std::to_string(++next); }
  Relation SourcePlan(const Source& source, const SqlCatalog& catalog) {
    auto resolve = [&]() -> Query {
      if (source.subquery) return SelectPlan(*source.subquery, catalog);
      auto name = Fold(source.name);
      if (auto cte = catalog.find(name); cte != catalog.end()) return cte->second;
      if (auto it = loaded.find(name); it != loaded.end()) return it->second;
      auto query = lookup(name);
      if (!query) Fail(source.pos, "unknown table " + source.name);
      return loaded.emplace(name, *query).first->second;
    };
    auto query = resolve();
    Scope columns;
    std::vector<Expr> rename;
    for (auto& f : query.schema().fields) {
      auto name = Fresh();
      columns.push_back({source.alias, f.name, name, f.type});
      rename.push_back(Col(f.name).Alias(name));
    }
    return {query.Select(std::move(rename)), std::move(columns)};
  }
  Relation From(const Select& s, const SqlCatalog& catalog) {
    if (s.from.empty()) {
      auto one = session.FromTable(Table::FromBatches({}, {})).Select({CountRows().Alias(Fresh())});
      if (s.where) one = one.Filter(Binder({}, one.schema(), none).Bind(*s.where, Type::Boolean));
      return {one, {}};
    }
    std::vector<Relation> inputs;
    std::set<std::string> aliases;
    Scope all;
    auto add_input = [&](const Source& source, bool visible) {
      if (!source.alias.empty() && !aliases.insert(Fold(source.alias)).second)
        Fail(source.pos, "duplicate relation alias " + source.alias);
      inputs.push_back(SourcePlan(source, catalog));
      const auto& columns = inputs.back().columns;
      if (visible) all.insert(all.end(), columns.begin(), columns.end());
    };
    for (const auto& table : s.from) {
      add_input(table.first, true);
      for (const auto& j : table.joins)
        add_input(j.source, j.type != JoinType::LeftAnti && j.type != JoinType::LeftSemi);
    }
    // Prune unused join payload columns before building either side of a join.
    std::set<std::string> needed;
    auto collect = [&](const E& e) {
      if (e.kind == Kind::Column || e.kind == Kind::Star)
        for (auto& r : inputs)
          for (auto& c : r.columns)
            if (Matches(e, c) || (e.kind == Kind::Star &&
                                  (e.qualifier.empty() || Fold(c.table) == Fold(e.qualifier))))
              needed.insert(c.physical);
      return !(e.kind == Kind::Call && e.text == "count" && !e.window && e.args.size() == 1 &&
               e.args[0].kind == Kind::Star);
    };
    for (auto& i : s.items) Walk(i.expr, collect);
    for (const auto& table : s.from)
      for (const auto& j : table.joins)
        if (j.on) Walk(*j.on, collect);
    if (s.where) Walk(*s.where, collect);
    if (s.having) Walk(*s.having, collect);
    for (auto& e : s.groups) Walk(e, collect);
    for (auto& o : s.order) Walk(o.expr, collect);
    if (inputs.size() > 1)
      for (auto& r : inputs) {
        std::vector<Expr> keep;
        for (auto& c : r.columns)
          if (needed.contains(c.physical)) keep.push_back(Col(c.physical));
        if (keep.empty() && !r.columns.empty()) keep.push_back(Col(r.columns.front().physical));
        if (keep.size() < r.columns.size()) r.query = r.query.Select(keep);
      }
    std::vector<const E*> where;
    if (s.where) SplitAnd(*s.where, where);
    bool commas = std::ranges::all_of(s.from, [](const auto& table) { return table.joins.empty(); });
    if (commas) {
      // Resolve against the whole FROM scope before pushing a predicate down.
      for (auto it = where.begin(); it != where.end();) {
        std::set<std::string> refs;
        Walk(**it, [&](const E& e) {
          if (e.kind == Kind::Column) refs.insert(Resolve(all, e).physical);
          return true;
        });
        auto input = std::ranges::find_if(inputs, [&](const auto& r) {
          return std::ranges::all_of(refs, [&](const auto& name) {
            return std::ranges::any_of(r.columns,
                                       [&](const auto& c) { return c.physical == name; });
          });
        });
        if (input == inputs.end()) {
          ++it;
          continue;
        }
        input->query = input->query.Filter(
            Binder(input->columns, input->query.schema(), none).Bind(**it, Type::Boolean));
        it = where.erase(it);
      }
    }
    auto join = [&](Relation& left, Relation& right, JoinType type, const E* condition,
                    Position pos, bool comma) {
      auto scope = left.columns;
      scope.insert(scope.end(), right.columns.begin(), right.columns.end());
      auto schema = left.query.schema();
      for (auto& field : right.query.schema().fields) schema.fields.push_back(field);
      Binder binder(scope, schema, none);
      std::vector<const E*> on;
      if (condition) SplitAnd(*condition, on);
      auto& candidates = comma && commas ? where : on;
      std::set<KeyPair> pairs;
      std::erase_if(candidates, [&](const E* term) {
        auto keys = JoinKeys(*term, left.columns, right.columns);
        bool covered = !keys.empty() && term->text == "=";
        pairs.merge(keys);
        return covered;
      });
      std::vector<std::string> lk, rk;
      for (const auto& [l, r] : pairs) {
        auto find_type = [](const Relation& relation, const std::string& name) {
          return std::ranges::find(relation.columns, name, &Column::physical)->type;
        };
        auto a = find_type(left, l), b = find_type(right, r);
        Type type = CommonType(a, b, pos);
        auto key = [&](Relation& relation, const std::string& name, Type actual) {
          if (actual == type) return name;
          auto field = Fresh();
          std::vector<Expr> cols;
          for (auto& f : relation.query.schema().fields) cols.push_back(Col(f.name));
          cols.push_back(Col(name).Cast(type).Alias(field));
          relation.query = relation.query.Select(cols);
          return field;
        };
        lk.push_back(key(left, l, a));
        rk.push_back(key(right, r, b));
      }
      std::optional<Expr> residual;
      for (auto term : on) {
        auto p = binder.Bind(*term, Type::Boolean);
        residual = residual ? residual->And(p) : p;
      }
      if (comma && !lk.empty()) type = JoinType::Inner;
      if (type == JoinType::Inner && lk.empty()) {
        left.query = left.query.Join(right.query, {}, {}, JoinType::Cross);
        if (residual) left.query = left.query.Filter(*residual);
      } else
        left.query = left.query.Join(right.query, lk, rk, type, residual);
      if (type != JoinType::LeftSemi && type != JoinType::LeftAnti) left.columns = std::move(scope);
    };
    size_t input_index = 0;
    std::optional<Relation> result;
    for (const auto& table : s.from) {
      auto joined = std::move(inputs[input_index++]);
      for (const auto& j : table.joins)
        join(joined, inputs[input_index++], j.type, j.on ? &*j.on : nullptr, j.source.pos, false);
      if (result) join(*result, joined, JoinType::Cross, nullptr, table.first.pos, true);
      else result = std::move(joined);
    }
    auto& left = *result;
    for (auto term : where)
      left.query = left.query.Filter(
          Binder(left.columns, left.query.schema(), none).Bind(*term, Type::Boolean));
    return std::move(left);
  }

  Query Group(const Query& input, const std::vector<Expr>& keys, std::vector<Expr> aggregates) {
    auto grouped_fields = input.Select(keys);
    auto& fields = grouped_fields.schema().fields;
    if (std::ranges::none_of(fields,
                             [](const auto& f) { return f.type.id() == TypeId::Decimal128; }))
      return input.GroupBy(keys, aggregates);
    // The hash index has no decimal keys. Sort complete partitions without
    // narrowing the decimal or changing equality for NULLs.
    std::vector<Expr> projection, output;
    std::vector<std::string> partitions;
    for (auto& f : input.schema().fields) projection.push_back(Col(f.name));
    for (size_t i = 0; i < keys.size(); ++i) {
      auto name = Fresh();
      projection.push_back(keys[i].Alias(name));
      partitions.push_back(name);
      output.push_back(Col(name).Alias(fields[i].name));
    }
    for (auto& agg : aggregates) output.push_back(Col(detail::ExprAccess::Get(agg).name));
    auto ordinal = Fresh();
    aggregates.push_back(RowNumber().Alias(ordinal));
    return input.Select(projection)
        .Window(partitions, {}, aggregates)
        .Filter(Col(ordinal).Equal(Lit(int64_t{1})))
        .Select(output);
  }

  Query SelectPlan(const Select& s, SqlCatalog catalog) {
    std::set<std::string> local;
    for (auto& [name, cte] : s.ctes) {
      if (!local.insert(Fold(name)).second) Fail(cte->pos, "duplicate CTE " + name);
      catalog.insert_or_assign(Fold(name), SelectPlan(*cte, catalog));
    }
    auto [q, scope] = From(s, catalog);
    std::vector<Item> items;
    for (const auto& item : s.items) {
      if (item.expr.kind != Kind::Star) {
        items.push_back(item);
        continue;
      }
      auto start = items.size();
      if (!item.alias.empty()) Fail(item.expr.pos, "cannot alias a star");
      for (auto& c : scope)
        if (item.expr.qualifier.empty() || Fold(item.expr.qualifier) == Fold(c.table)) {
          E e{Kind::Column, c.name, item.expr.pos, {}, c.table};
          e.physical = c.physical;
          items.push_back({std::move(e), c.name});
        }
      if (items.size() == start) Fail(item.expr.pos, "star matches no columns");
    }
    auto output_ref = [&](const E& e, bool aliases_first) -> const E& {
      if (e.kind == Kind::Number && e.text.find_first_not_of("0123456789") == std::string::npos) {
        auto index = Integer(e);
        if (index < 1 || static_cast<size_t>(index) > items.size())
          Fail(e.pos, "position outside select list");
        return items[index - 1].expr;
      }
      if (e.kind == Kind::Column && e.qualifier.empty() && (aliases_first || !Find(scope, e))) {
        for (auto& i : items)
          if (!i.alias.empty() && Fold(i.alias) == Fold(e.text)) return i.expr;
      }
      return e;
    };
    std::vector<Replacement> replacements;
    std::vector<Expr> keys, aggregates;
    Binder source(scope, q.schema(), none);
    for (auto& group : s.groups) {
      const auto& e = output_ref(group, false);
      auto name = Fresh();
      keys.push_back(source.Bind(e).Alias(name));
      replacements.push_back({&e, name});
    }
    std::vector<const E*> windows;
    auto discover = [&](const E& e) {
      if (e.window) windows.push_back(&e);
      if (!Aggregate(e)) return true;
      for (auto& r : replacements)
        if (Same(scope, e, *r.expr)) return false;
      auto name = Fresh();
      aggregates.push_back(source.Function(e).Alias(name));
      replacements.push_back({&e, name});
      return false;
    };
    for (auto& i : items) Walk(i.expr, discover);
    if (s.having) Walk(*s.having, discover);
    for (auto& o : s.order) Walk(o.expr, discover);
    if (s.having && keys.empty() && aggregates.empty())
      aggregates.push_back(CountRows().Alias(Fresh()));
    if (!keys.empty())
      q = Group(q, keys, aggregates);
    else if (!aggregates.empty())
      q = q.Select(aggregates);
    bool grouped = !keys.empty() || !aggregates.empty();
    if (s.having) {
      auto expanded = *s.having;
      auto expand = [&](auto&& self, E& e) -> void {
        if (e.kind == Kind::Column && e.qualifier.empty() && !Find(scope, e)) {
          for (auto& item : items)
            if (Fold(item.alias) == Fold(e.text)) {
              e = item.expr;
              return;
            }
        }
        for (auto& arg : e.args) self(self, arg);
      };
      expand(expand, expanded);
      q = q.Filter(Binder(scope, q.schema(), replacements, grouped).Bind(expanded, Type::Boolean));
    }
    for (auto e : windows) {
      if (std::ranges::any_of(replacements, [&](const auto& r) {
            return r.expr->window && Same(scope, *r.expr, *e);
          })) continue;
      Binder binder(scope, q.schema(), replacements, grouped);
      std::vector<std::string> parts;
      std::vector<SortKey> order;
      std::vector<Expr> project;
      for (auto& f : q.schema().fields) project.push_back(Col(f.name));
      auto field = [&](const E& key) {
        auto name = Fresh();
        project.push_back(binder.Bind(key).Alias(name));
        return name;
      };
      for (auto& p : e->window->partition) parts.push_back(field(p));
      for (auto& o : e->window->order)
        order.push_back({field(o.expr), o.descending, o.nulls_first});
      auto name = Fresh();
      auto fn = binder.Function(*e, &session).Alias(name);
      q = q.Select(project).Window(parts, order, {fn});
      replacements.push_back({e, name});
    }
    Binder binder(scope, q.schema(), replacements, grouped);
    std::vector<Expr> project, output, distinct;
    std::vector<std::string> names;
    std::set<std::string> used;
    for (auto& i : items) {
      auto name = i.alias.empty() ? (i.expr.kind == Kind::Column ? Resolve(scope, i.expr).name
                                                                 : std::string(i.expr.spelling))
                                  : i.alias;
      auto base = name;
      for (size_t n = 1; !used.insert(Fold(name)).second; ++n)
        name = base + "_" + std::to_string(n);
      auto field = Fresh();
      names.push_back(field);
      project.push_back(binder.Get(i.expr).expr.Alias(field));
      output.push_back(Col(field).Alias(name));
      distinct.push_back(Col(field));
    }
    std::vector<SortKey> order;
    for (auto& o : s.order) {
      const auto& key = output_ref(o.expr, true);
      size_t i = 0;
      while (i < items.size() && &items[i].expr != &key && !Same(scope, items[i].expr, key)) ++i;
      std::string field;
      if (i < items.size())
        field = names[i];
      else {
        if (s.distinct) Fail(key.pos, "ORDER BY expression must appear in DISTINCT select list");
        field = Fresh();
        project.push_back(binder.Bind(key).Alias(field));
      }
      order.push_back({field, o.descending, o.nulls_first});
    }
    q = q.Select(project);
    if (s.distinct) q = Group(q, distinct, {});
    if (!order.empty()) q = q.Sort(order);
    if (s.limit) q = q.Limit(*s.limit);
    return q.Select(output);
  }
};
}  // namespace
Query Plan(const Session& session, const Select& select, const TableLookup& lookup) {
  try {
    return Planner{session, lookup}.SelectPlan(select, {});
  } catch (const EngineError& e) {
    if (std::string_view(e.what()).starts_with("SQL line ") ||
        (e.code() != ErrorCode::Invalid && e.code() != ErrorCode::Type &&
         e.code() != ErrorCode::NotImplemented))
      throw;
    Fail(select.pos, e.what());
  }
}
}  // namespace quixote::sql

namespace quixote {
Query Session::Sql(std::string_view statement, const SqlCatalog& tables) const {
  auto select = sql::Parse(statement);
  SqlCatalog catalog;
  auto binding = detail::RuntimeAccess::Bind(*this);
  for (auto& [name, q] : tables) {
    if (q.data_->binding.session != binding.session)
      sql::Fail(select.pos, "table belongs to another session: " + name);
    if (!catalog.emplace(sql::Fold(name), q).second)
      sql::Fail(select.pos, "duplicate table " + name);
  }
  return sql::Plan(*this, select, [&](const std::string& name) -> std::optional<Query> {
    auto it = catalog.find(name);
    return it == catalog.end() ? std::nullopt : std::optional(it->second);
  });
}
}  // namespace quixote
