// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "batch.h"
#include "expression.h"
#include "simd_filter.h"
#include <array>

namespace quixote::detail {
// A bounded prefix of simple predicates can be evaluated directly on scan storage.
// Unsupported expressions continue through the normal expression evaluator.
struct FilterRanges {
  std::array<RangeColumn, 4> columns{};
  size_t size = 0;
  size_t predicates = 0;
  std::span<const RangeColumn> view() const { return {columns.data(), size}; }
};
// Use the same physical representation that the expression evaluator selected.
bool UsesInt32Lanes(Type, const Column&);
// Refine an existing ascending selection, or fill it from all rows.
std::optional<size_t> SelectColumnPairs(const BoundExpr&, std::span<const Column>, uint64_t begin,
    uint64_t count, std::span<uint32_t> output, bool all_rows);
FilterRanges BindRanges(const BoundPlan&, std::span<const Column>, uint64_t begin);
}
