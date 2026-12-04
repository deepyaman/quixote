// SPDX-License-Identifier: MIT
#pragma once
#include "quixote/runtime.h"

namespace quixote {
// Link Quixote::tbb to select the optional shared-oneTBB CPU executor.
// Query admission and the fixed I/O pool have the same policies as Runtime::Make.
QUIXOTE_EXPORT std::shared_ptr<Runtime> MakeTbbRuntime(RuntimeOptions options = {});
}  // namespace quixote
