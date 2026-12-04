// SPDX-License-Identifier: MIT
#pragma once
#include "quixote/c_abi.h"
#include "quixote/query.h"

namespace quixote {
// Successful imports consume the live C structs (release becomes null). Failure
// leaves caller ownership intact. Foreign buffers must remain immutable.
QUIXOTE_EXPORT Batch ImportArray(ArrowSchema* schema, ArrowArray* array);
QUIXOTE_EXPORT std::shared_ptr<BatchSource> ImportStream(ArrowArrayStream* stream);
// Output structs must be empty (release == null). Their owners are independent
// of one another, the query and the runtime. Stream callbacks are serialized by
// the consumer, including release; cancellation cannot interrupt foreign calls.
QUIXOTE_EXPORT void ExportArray(const Batch&, ArrowSchema*, ArrowArray*);
QUIXOTE_EXPORT void ExportStream(ResultStream, ArrowArrayStream*);
QUIXOTE_EXPORT void ExportTable(const Table&, ArrowArrayStream*);
}  // namespace quixote
