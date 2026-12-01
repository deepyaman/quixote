// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "shared_subplan.h"

namespace quixote::detail {
JoinChild CountSetInputs(const SetPlan& plan, const Schema& schema);
// Select the next output batch's gather indices. Returns true when groups is exhausted.
class SetRowCursor {
 public:
  bool Select(const Batch& groups, SetKind kind, uint64_t memory_limit,
              std::pmr::vector<uint32_t>& rows);
 private:
  uint32_t row_ = 0;
  uint64_t remaining_ = 0;
};

Invocation EmitSetRows(SetKind kind, Schema schema, std::shared_ptr<OutputState> groups,
                       std::shared_ptr<OutputState> output);
}  // namespace quixote::detail
