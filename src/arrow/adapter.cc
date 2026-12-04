// SPDX-License-Identifier: MIT
#include "quixote/arrow.h"
#include "interchange/internal.h"
#include <arrow/c/bridge.h>
#include <arrow/record_batch.h>
#include <arrow/result.h>
#include <arrow/status.h>

namespace quixote {
namespace {
void Check(const arrow::Status& status) {
  if (status.ok()) return;
  if (status.IsOutOfMemory()) throw std::bad_alloc();
  ErrorCode code = ErrorCode::Internal;
  if (status.IsInvalid()) code = ErrorCode::Invalid;
  else if (status.IsTypeError()) code = ErrorCode::Type;
  else if (status.IsCapacityError()) code = ErrorCode::ResourceLimit;
  else if (status.IsCancelled()) code = ErrorCode::Cancelled;
  else if (status.IsIOError()) code = ErrorCode::IO;
  else if (status.IsNotImplemented()) code = ErrorCode::NotImplemented;
  throw EngineError(code, status.ToString());
}
}  // namespace

Batch FromArrow(const std::shared_ptr<arrow::RecordBatch>& batch) {
  if (!batch) throw EngineError(ErrorCode::Invalid, "Arrow batch is null");
  detail::interop::Owned<ArrowArray> array;
  detail::interop::Owned<ArrowSchema> schema;
  Check(arrow::ExportRecordBatch(*batch, &array.value, &schema.value));
  return ImportArray(&schema.value, &array.value);
}
std::shared_ptr<BatchSource> FromArrow(std::shared_ptr<arrow::RecordBatchReader> reader) {
  if (!reader) throw EngineError(ErrorCode::Invalid, "Arrow reader is null");
  detail::interop::Owned<ArrowArrayStream> stream;
  Check(arrow::ExportRecordBatchReader(std::move(reader), &stream.value));
  return ImportStream(&stream.value);
}
std::shared_ptr<arrow::RecordBatch> ToArrow(const Batch& batch) {
  detail::interop::Owned<ArrowArray> array;
  detail::interop::Owned<ArrowSchema> schema;
  ExportArray(batch, &schema.value, &array.value);
  auto result = arrow::ImportRecordBatch(&array.value, &schema.value);
  Check(result.status());
  return std::move(result).ValueOrDie();
}
std::shared_ptr<arrow::RecordBatchReader> ToArrow(ResultStream stream) {
  detail::interop::Owned<ArrowArrayStream> exported;
  ExportStream(std::move(stream), &exported.value);
  auto result = arrow::ImportRecordBatchReader(&exported.value);
  Check(result.status());
  return std::move(result).ValueOrDie();
}
}  // namespace quixote
