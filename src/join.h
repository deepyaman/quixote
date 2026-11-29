// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "pipeline.h"

namespace quixote::detail {
struct JoinChild {
  std::shared_ptr<Input> input;
  std::shared_ptr<const BoundPlan> plan;
};
struct JoinPlan {
  JoinChild left, right;
  JoinType type;
  Schema schema, combined;
  std::vector<std::size_t> left_keys, right_keys;
  std::optional<BoundPlan> filter;
};
std::shared_ptr<const JoinPlan> BindJoin(JoinChild left, JoinChild right,
    const std::vector<std::string>& left_keys, const std::vector<std::string>& right_keys,
    JoinType type, const std::optional<Expr>& filter, const std::string& suffix);
Invocation MakeJoinPipeline(std::shared_ptr<const JoinPlan> plan,
    std::shared_ptr<OutputState> left, std::shared_ptr<OutputState> right,
    std::shared_ptr<OutputState> output, std::shared_ptr<std::atomic<bool>> built,
    std::size_t contexts);
}  // namespace quixote::detail
