// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "kernels.h"

namespace quixote::detail {
bool SupportsDecimalProduct(const BoundPlan&);
bool FilterDecimalProduct(const BoundPlan&, std::span<const Column> filters,
                          std::span<const Column> output, uint64_t begin, uint64_t count,
                          DecimalSum&, Accumulator&);
}
