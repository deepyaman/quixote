// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "kernels.h"
#include "range_selection.h"

namespace quixote::detail {
struct DecimalProduct {
  size_t left_column, right_column;
  Type product_type, factor_type;
  std::optional<Int128> subtract_from;

  void Accumulate(const FilterRanges&, const Column& left, const Column& right,
                  uint64_t begin, uint64_t count, DecimalSum&, Accumulator&) const;
};
std::optional<DecimalProduct> BindDecimalProduct(const BoundPlan&);
}
