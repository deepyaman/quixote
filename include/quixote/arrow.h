// SPDX-License-Identifier: MIT
#pragma once
#include "quixote/query.h"

namespace arrow {
class RecordBatch;
class RecordBatchReader;
}
namespace quixote {
// Link the optional Quixote::arrow target. Supported buffers are borrowed
// through Arrow's official C bridge; inputs must remain immutable until release.
QUIXOTE_EXPORT Batch FromArrow(const std::shared_ptr<arrow::RecordBatch>& batch);
QUIXOTE_EXPORT std::shared_ptr<BatchSource> FromArrow(std::shared_ptr<arrow::RecordBatchReader> reader);
QUIXOTE_EXPORT std::shared_ptr<arrow::RecordBatch> ToArrow(const Batch& batch);
QUIXOTE_EXPORT std::shared_ptr<arrow::RecordBatchReader> ToArrow(ResultStream stream);
}  // namespace quixote
