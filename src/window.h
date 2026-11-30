// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "pipeline.h"

namespace quixote::detail {
struct WindowFunction {
  Op op;
  size_t column = 0;
  uint64_t offset = 0;
  std::shared_ptr<const BoundExpr> fallback, aggregate;
};
struct WindowPlan {
  std::vector<BoundPlan::OrderKey> keys;
  size_t partition_keys;
  std::vector<WindowFunction> functions;
};
Invocation MakeWindowPipeline(std::shared_ptr<Input>, std::shared_ptr<const BoundPlan>,
                              std::shared_ptr<OutputState>);
}  // namespace quixote::detail
