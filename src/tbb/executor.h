// SPDX-License-Identifier: MIT
#pragma once
#include "../executor.h"

namespace quixote::detail {
std::unique_ptr<Executor> MakeTbbExecutor(std::size_t workers);
}  // namespace quixote::detail
