// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "join.h"

namespace quixote::detail {
// Keep logical parents as well as the eagerly bound, fused physical plan.
// A unary operator only needs rebinding when its input becomes a replay.
struct QueryData {
  SessionBinding binding;
  std::shared_ptr<Input> input;
  std::shared_ptr<const BoundPlan> plan;
  std::shared_ptr<const QueryData> left, right;
  using BindUnary = std::function<BoundPlan(const BoundPlan&)>;
  BindUnary bind;
  static std::shared_ptr<QueryData> Derive(std::shared_ptr<const QueryData> parent, BindUnary bind);
};

PreparedPipeline PrepareQuery(const QueryData&, std::shared_ptr<OutputState>, bool collect,
                              size_t contexts, uint64_t limit);
}  // namespace quixote::detail
