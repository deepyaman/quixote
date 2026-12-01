// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "shared_subplan.h"

namespace quixote::detail {
JoinChild CountSetInputs(const SetPlan& plan, const Schema& schema);
Invocation EmitSetRows(SetKind kind, Schema schema, std::shared_ptr<OutputState> groups,
                       std::shared_ptr<OutputState> output);
}  // namespace quixote::detail
