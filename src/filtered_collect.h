// SPDX-License-Identifier: MIT
#pragma once
#include "pipeline.h"

namespace quixote::detail {
// Finite filtered collection uses context-owned ranges, scratch and output.
Invocation MakeFilteredCollect(std::shared_ptr<Input> input,
    std::shared_ptr<const BoundPlan> plan, std::shared_ptr<OutputState> output,
    std::size_t contexts);
}  // namespace quixote::detail
