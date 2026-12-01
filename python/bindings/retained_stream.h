// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "interchange/internal.h"
#include <cerrno>
#include <new>

namespace quixote::python {
// Retaining Python sources can fail after get_next has consumed a batch.
// At that point releasing the inner stream cancels/drains a live cursor.
struct RetainedStream {
  explicit RetainedStream(const quixote::Schema& schema) : schema(schema) {}
  quixote::Schema schema;
  detail::interop::Owned<ArrowArrayStream> inner;
  static constexpr const char* oom = "out of memory retaining Arrow batch sources";
  const char* last_error = nullptr;
  bool retention_failed = false;

  template <class Retain>
  int NextBatch(ArrowArray* out, Retain retain) noexcept {
    if (retention_failed) {
      if (!out) { last_error = "array output is null"; return EINVAL; }
      *out = {};
      last_error = oom;
      return ENOMEM;
    }
    auto& stream = inner.value;
    int code = stream.get_next(&stream, out);
    if (code || !out->release) return code;
    try {
      retain(out);
      return 0;
    } catch (const std::bad_alloc&) {
      retention_failed = true;
      last_error = oom;
      detail::interop::Release(out);
      *out = {};
      detail::interop::Release(&stream);
      return ENOMEM;
    }
  }
  int GetSchema(ArrowSchema* out) noexcept {
    if (!retention_failed) return inner.value.get_schema(&inner.value, out);
    if (!out) { last_error = "schema output is null"; return EINVAL; }
    *out = {};
    try {
      detail::interop::WriteSchema(schema, out);
      last_error = nullptr;
      return 0;
    } catch (const std::bad_alloc&) {
      last_error = "out of memory exporting Arrow schema";
      return ENOMEM;
    } catch (...) {
      last_error = "cannot export Arrow schema";
      return EINVAL;
    }
  }
  const char* LastError() noexcept {
    if (retention_failed) return last_error;
    return inner.value.get_last_error(&inner.value);
  }
};
}  // namespace quixote::python
