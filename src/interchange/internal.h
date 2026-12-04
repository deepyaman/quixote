// SPDX-License-Identifier: MIT
#pragma once
#include "quixote/interchange.h"
#include "quixote/error.h"
#include "nanoarrow/nanoarrow.h"

namespace quixote::detail::interop {
template <class T> void Release(T* value) noexcept {
  if (value->release) {
    try { value->release(value); } catch (...) {}
    value->release = nullptr;
  }
}
template <class T> struct Owned {
  T value{};
  ~Owned() { Release(&value); }
  Owned() = default;
  Owned(const Owned&) = delete;
  Owned& operator=(const Owned&) = delete;
  void MoveTo(T* out) noexcept { *out = value; value.release = nullptr; }
};
void Check(int code, const ArrowError& error);
Schema ReadSchema(const ArrowSchema* schema);
void WriteSchema(const Schema& schema, ArrowSchema* out);
Batch ReadArray(const ArrowSchema* schema, ArrowArray* array);
void WriteArray(const Batch& batch, ArrowArray* out);
}  // namespace quixote::detail::interop
