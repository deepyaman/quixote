// SPDX-License-Identifier: MIT
#pragma once
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "expression.h"
#include "vortex/ffi.h"

namespace quixote::detail::vortex {
// Translates a scan stage's complete predicate list into one Vortex filter, or
// returns nothing when any predicate lacks an exactly equivalent Vortex form.
// Pushdown is all or nothing: a pushed slice tells the pipeline every predicate
// has been applied. Column references index `columns` (the stage's filter
// columns, by name and type).
std::optional<ExpressionHandle> TranslatePredicates(std::span<const std::shared_ptr<const BoundExpr>> predicates,
                                                    std::span<const Field> columns);
}  // namespace quixote::detail::vortex
