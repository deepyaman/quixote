// SPDX-License-Identifier: MIT
#include <new>
#include "quixote/error.h"

extern "C" QUIXOTE_EXPORT void ThrowBudgetError() {
  throw quixote::EngineError(quixote::ErrorCode::ResourceLimit,
                            "query reservation exceeded");
}

extern "C" QUIXOTE_EXPORT void ThrowAllocationError() { throw std::bad_alloc(); }
