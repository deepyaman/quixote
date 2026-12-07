// SPDX-License-Identifier: MIT
// Aggregation below a join ("eager aggregation").
//
//   SELECT a.x, sum(b.v) FROM a JOIN b ON a.k = b.k GROUP BY a.x
//
// joins every row of b before it groups. When each aggregate reads one input only, that
// input can be grouped by its join key first, and the join then carries one row for each
// key instead of one for each row:
//
//   SELECT a.x, sum(p.s) FROM a JOIN (SELECT k, sum(v) AS s FROM b GROUP BY k) p ON a.k = p.k
//   GROUP BY a.x
//
// A row of a that matches n rows of b contributes their sum either way, so the result is
// the same without any assumption that a.k is unique.
#include <algorithm>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

#include "expression.h"
#include "query.h"
#include "sql/cardinality.h"
#include "sql/join_order.h"
#include "sql/planner_internal.h"

namespace quixote::sql {
namespace {
using detail::ExprAccess;
using detail::ExprNode;
using detail::Op;

void CollectColumns(const ExprNode& node, std::vector<std::string>& out) {
  if (node.op == Op::Column) out.push_back(node.name);
  for (const auto* child : {node.left.get(), node.right.get(), node.otherwise.get()}) {
    if (child) CollectColumns(*child, out);
  }
  for (const auto& [name, field] : node.fields) CollectColumns(ExprAccess::Get(field), out);
}

std::unordered_set<std::string> PhysicalNames(const Relation& rel) {
  std::unordered_set<std::string> names;
  for (const auto& c : rel.columns) names.insert(c.physical);
  return names;
}

enum class Side { None, Other, Aggregated, Mixed };

// Which join input the expression reads. A column that belongs to neither input, such as
// a join key column, counts as mixed so that the rewrite is not applied.
Side SideOf(const ExprNode& node, const std::unordered_set<std::string>& aggregated,
            const std::unordered_set<std::string>& other) {
  std::vector<std::string> columns;
  CollectColumns(node, columns);
  Side side = Side::None;
  for (const auto& name : columns) {
    const Side here = aggregated.count(name) ? Side::Aggregated : other.count(name) ? Side::Other : Side::Mixed;
    if (here == Side::Mixed || (side != Side::None && side != here)) return Side::Mixed;
    side = here;
  }
  return side;
}

// Whether the expression is NULL whenever all of its columns are. An outer join pads a
// row without a match with NULL columns, and the original plan evaluates the expression
// on that row. Below the join there is no such row, so the padded result must be NULL.
bool NullOnPaddedRow(const ExprNode& node) {
  switch (node.op) {
    case Op::Column: return true;
    case Op::Add: case Op::Subtract: case Op::Multiply: case Op::Divide: case Op::Modulo:
      return (node.left && NullOnPaddedRow(*node.left)) || (node.right && NullOnPaddedRow(*node.right));
    case Op::Negate: case Op::Cast: return node.left && NullOnPaddedRow(*node.left);
    default: return false;
  }
}

Type BoundType(const std::vector<ColumnRef>& cols, const Expr& expr) {
  Schema schema;
  schema.fields.reserve(cols.size());
  for (const auto& c : cols) schema.fields.push_back({c.physical, c.type, c.nullable, {}});
  return detail::BindSelect(detail::BindInput(schema), {expr}).schema.fields.front().type;
}

// Whether a sum of sums gives what one sum gives. Integer sums wrap, so any split of the
// rows adds up to the same value. A floating-point sum depends on the order of its
// additions either way. A decimal sum fails beyond 38 digits, and a partial sum could
// pass that limit when the total does not; with at most 19 digits of input it cannot.
bool SumSplits(Type argument) {
  if (argument.integer_bits() || argument.is_floating()) return true;
  return argument.id() == TypeId::Decimal128 && argument.precision() <= 19;
}

std::optional<Query> AggregateInput(PlannerState& st, const TopJoin& join, bool aggregate_right,
                                    const std::vector<Expr>& keys, const std::vector<AggBinding>& aggs,
                                    const Query& grouped) {
  const Relation& input = aggregate_right ? join.right : join.left;
  const Relation& other = aggregate_right ? join.left : join.right;
  const auto& input_keys = aggregate_right ? join.right_keys : join.left_keys;
  // An outer join keeps every row of its preserved input, and pads rows of that input
  // that have no match with NULLs from the other one.
  const bool preserved = join.type == (aggregate_right ? JoinType::Right : JoinType::Left);
  const bool padded = join.type == (aggregate_right ? JoinType::Left : JoinType::Right);
  const auto input_names = PhysicalNames(input), other_names = PhysicalNames(other);
  // The original plan evaluates an expression on joined rows only. Below the join it also
  // runs on rows without a match, where it must not fail.
  const auto safe_below = [&](const Expr& expr) {
    if (padded && !NullOnPaddedRow(ExprAccess::Get(expr))) return false;
    return preserved || IsNonThrowingScalarBound(input.columns, expr);
  };

  std::vector<Expr> below_keys, below_aggs, final_keys, final_aggs, output, other_keys;
  for (const auto& key : input_keys) below_keys.push_back(Col(key));
  for (const auto& key : keys) {
    const auto& alias = ExprAccess::Get(key);
    if (alias.op != Op::Alias) return std::nullopt;
    switch (SideOf(alias, input_names, other_names)) {
      case Side::Mixed: return std::nullopt;
      case Side::Aggregated: {
        const Expr value = ExprAccess::Make(*alias.left);
        if (!safe_below(value)) return std::nullopt;
        const std::string below = st.FreshCol("__pk");
        below_keys.push_back(value.Alias(below));
        final_keys.push_back(Col(below).Alias(alias.name));
        break;
      }
      default:
        final_keys.push_back(key);
        other_keys.push_back(key);
    }
    output.push_back(Col(alias.name));
  }
  for (const auto& agg : aggs) {
    const auto& alias = ExprAccess::Get(agg.agg_expr);
    if (alias.op != Op::Alias) return std::nullopt;
    const auto& reduction = *alias.left;
    const std::string partial = st.FreshCol("__pa"), total = st.FreshCol("__fa");
    Expr combined = Col(partial);
    if (reduction.op == Op::CountRows) {
      below_aggs.push_back(CountRows().Alias(partial));
      // A padded row is one row of the join output.
      combined = (padded ? Coalesce({Col(partial), Lit(int64_t{1})}) : Col(partial)).Sum();
    } else {
      // A constant argument is not NULL on a padded row, so it counts as the other side's.
      if (!reduction.left || SideOf(*reduction.left, input_names, other_names) != Side::Aggregated) {
        return std::nullopt;
      }
      const Expr argument = ExprAccess::Make(*reduction.left);
      if (!safe_below(argument)) return std::nullopt;
      switch (reduction.op) {
        case Op::Count:
          below_aggs.push_back(argument.Count().Alias(partial));
          combined = Coalesce({Col(partial), Lit(int64_t{0})}).Sum();
          break;
        case Op::Sum:
          if (!SumSplits(BoundType(input.columns, argument))) return std::nullopt;
          below_aggs.push_back(argument.Sum().Alias(partial));
          combined = Col(partial).Sum();
          break;
        case Op::Min:
          below_aggs.push_back(argument.Min().Alias(partial));
          combined = Col(partial).Min();
          break;
        case Op::Max:
          below_aggs.push_back(argument.Max().Alias(partial));
          combined = Col(partial).Max();
          break;
        // AVG, variance, ANY_VALUE and COUNT(DISTINCT) are not combined from partial results.
        default: return std::nullopt;
      }
    }
    final_aggs.push_back(std::move(combined).Alias(total));
    // COUNT of no rows is 0; the sum of no partial counts is NULL.
    output.push_back((agg.is_count ? Coalesce({Col(total), Lit(int64_t{0})}) : Col(total)).Alias(agg.physical));
  }

  // The rewrite pays for itself when no part of the new plan does more work than the
  // part it replaces. Grouping into many groups costs much more for each row than a join
  // or a grouping into few, so three things must hold:
  //  - The join key has no more distinct values than the grouping keys that the other
  //    input supplies. The grouping below the join is then no finer than the one above.
  //  - The join keeps the rows of this input. Otherwise the original plan grouped only
  //    the rows that joined, and grouping all of them first would read more.
  //  - At most half as many groups as rows come out, to pay for the second grouping.
  // File metadata bounds a distinct count for integer columns. Without a bound there is
  // no evidence for the first and third, and the plan stays as it was.
  const auto distinct_bound = [](const Query& query, const std::vector<Expr>& columns) -> std::optional<double> {
    if (columns.empty()) return 1.0;
    double product = 1.0;
    for (const auto& distinct : EstimateQueryStats(query.Select(columns)).col_ndv) {
      if (!distinct) return std::nullopt;
      product *= std::max(1.0, *distinct);
    }
    return product;
  };
  std::vector<Expr> join_keys;
  for (const auto& key : input_keys) join_keys.push_back(Col(key));
  const auto join_groups = distinct_bound(input.query, join_keys);
  const auto other_groups = distinct_bound(other.query, other_keys);
  const auto below_groups = distinct_bound(input.query, below_keys);
  if (!join_groups || !other_groups || !below_groups || *join_groups > *other_groups) return std::nullopt;
  const double input_rows = EstimateCardinality(input.query);
  if (EstimateCardinality(join.built) < input_rows || 2 * *below_groups > input_rows) return std::nullopt;
  const Query below = input.query.GroupBy(std::move(below_keys), std::move(below_aggs));

  const Query& left = aggregate_right ? other.query : below;
  const Query& right = aggregate_right ? below : other.query;
  // Build the join on its smaller input, as the other joins do.
  const Query joined = EstimateCardinality(left) < EstimateCardinality(right)
      ? right.Join(left, join.right_keys, join.left_keys, FlipJoinType(join.type))
      : left.Join(right, join.left_keys, join.right_keys, join.type);
  Query result = (keys.empty() ? joined.Select(std::move(final_aggs))
                               : joined.GroupBy(std::move(final_keys), std::move(final_aggs)))
                     .Select(std::move(output));
  // Later stages bind to the grouped columns by name and type.
  const auto& expected = detail::QueryAccess::OutputSchema(grouped).fields;
  const auto& actual = detail::QueryAccess::OutputSchema(result).fields;
  if (expected.size() != actual.size()) return std::nullopt;
  for (size_t i = 0; i < expected.size(); ++i) {
    if (expected[i].name != actual[i].name || expected[i].type != actual[i].type ||
        expected[i].nullable != actual[i].nullable) {
      return std::nullopt;
    }
  }
  return result;
}
}  // namespace

std::optional<Query> AggregateBelowJoin(PlannerState& st, const Relation& rel, const std::vector<Expr>& keys,
                                        const std::vector<AggBinding>& aggs, const Query& grouped) {
  const auto& join = rel.top_join;
  if (!join || st.inferred_params || aggs.empty()) return std::nullopt;
  // A filter or projection added after the join is not part of the recorded inputs.
  if (&detail::QueryAccess::Data(rel.query) != &detail::QueryAccess::Data(join->built)) return std::nullopt;
  for (const bool aggregate_right : {true, false}) {
    if (auto result = AggregateInput(st, *join, aggregate_right, keys, aggs, grouped)) return result;
  }
  return std::nullopt;
}

}  // namespace quixote::sql
