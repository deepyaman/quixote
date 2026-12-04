// SPDX-License-Identifier: MIT
#pragma once
#include "../../../src/pipeline.h"

namespace quixote::detail {
Invocation MakeContextCollect(std::shared_ptr<Input> input,
    std::shared_ptr<const BoundPlan> plan, std::shared_ptr<OutputState> output,
    std::size_t contexts);
}
