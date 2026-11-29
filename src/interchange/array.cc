// SPDX-License-Identifier: Apache-2.0
#include "internal.h"
#include "batch.h"
#include "vendor/arrow/bit_util.h"
#include <cstring>
#include <limits>
#include <map>

namespace quixote::detail::interop {
namespace {
struct View {
  ArrowArrayView value{};
  ~View() { ArrowArrayViewReset(&value); }
};
void CheckArray(const ArrowArray* array, int buffers, int64_t children, std::size_t value_bits) {
  if (!array || !array->release || array->length < 0 || array->offset < 0 ||
      array->length > INT64_MAX - array->offset || array->null_count < -1 ||
      array->null_count > array->length || array->n_buffers != buffers ||
      !array->buffers || array->n_children != children || (children && !array->children)) {
    throw EngineError(ErrorCode::Invalid, "invalid or released Arrow array");
  }
  if (array->dictionary) throw EngineError(ErrorCode::NotImplemented, "dictionary arrays are unsupported");
  // nanoarrow computes a signed bit extent and rounds it up to eight bits.
  // Reject before that intermediate multiplication/addition, not just bytes.
  if (array->offset + array->length > (INT64_MAX - 7) / value_bits) {
    throw EngineError(ErrorCode::Invalid, "Arrow array bit extent overflows");
  }
  if (array->null_count > 0 && !array->buffers[0]) {
    throw EngineError(ErrorCode::Invalid, "nulls require a validity buffer");
  }
}
struct ArrayOwner { Owned<ArrowArray> array; };

struct ExportedArray {
  explicit ExportedArray(Batch value) : batch(std::move(value)) {}
  ~ExportedArray() { for (auto& child : child_values) Release(&child); }
  Batch batch;
  std::vector<const void*> buffers;
  std::vector<ArrowArray> child_values;
  std::vector<ArrowArray*> children;
};
void ReleaseExport(ArrowArray* out) noexcept {
  if (!out || !out->release) return;
  out->release = nullptr;
  try { delete static_cast<ExportedArray*>(out->private_data); } catch (...) {}
  out->private_data = nullptr;
}
}  // namespace

Batch ReadArray(const ArrowSchema* schema, ArrowArray* array) {
  auto native_schema = ReadSchema(schema);
  const bool root = std::strcmp(schema->format, "+s") == 0;
  CheckArray(array,
             root                                         ? 1
             : native_schema.fields[0].type == Type::Utf8 ? 3
                                                          : 2,
             root ? schema->n_children : 0,
             root                                         ? 1
             : native_schema.fields[0].type == Type::Utf8 ? 32
                                                          : ValueBitWidth(native_schema.fields[0].type));
  if (root) {
    for (int64_t i = 0; i < array->n_children; ++i) {
      auto type = native_schema.fields[i].type;
      CheckArray(array->children[i], type == Type::Utf8 ? 3 : 2, 0,
                 type == Type::Utf8 ? 32 : ValueBitWidth(type));
    }
  }
  View view; ArrowError error{};
  Check(ArrowArrayViewInitFromSchema(&view.value, schema, &error), error);
  // Minimal validation checks buffer presence and child extents without
  // dereferencing possibly unaligned foreign offsets. MakeBatch validates
  // the entire selected string range with memcpy before taking ownership.
  Check(ArrowArrayViewSetArrayMinimal(&view.value, array, &error), error);
  if (root && array->buffers[0]) {
    const auto* bits = static_cast<const uint8_t*>(array->buffers[0]);
    for (int64_t i = 0; i < array->length; ++i) {
      if (!bits::GetBit(bits, array->offset + i)) {
        throw EngineError(ErrorCode::NotImplemented, "null record-batch rows are unsupported");
      }
    }
  }
  auto owner = std::make_shared<ArrayOwner>();
  auto ledger = std::make_shared<MemoryLedger>();
  auto budget = std::make_shared<QueryBudget>(ledger, UINT64_MAX);
  std::vector<Column> columns;
  // C Data exposes logical extents, not allocation capacities. Deduplicate identical
  // address/extent views here; the one release owner keeps all foreign storage alive.
  std::map<std::pair<const void*, std::size_t>, Buffer> buffers;
  auto import = [&](const void* ptr, std::size_t bytes) -> Buffer {
    if (!ptr || bytes == 0) return {};
    auto [it, fresh] = buffers.try_emplace({ptr, bytes});
    if (fresh) it->second = Buffer::Import(ledger, owner,
        {static_cast<const std::byte*>(ptr), bytes});
    return it->second;
  };
  for (std::size_t i = 0; i < native_schema.fields.size(); ++i) {
    const auto* child = root ? array->children[i] : array;
    if (array->length == 0) { columns.push_back({}); continue; }
    const uint64_t offset = child->offset + (root ? array->offset : 0);
    const uint64_t end = offset + array->length;
    const auto bitmap_bytes = end / 8 + (end % 8 != 0);
    const auto type = native_schema.fields[i].type;
    if (type == Type::Utf8) {
      int32_t last;
      std::memcpy(&last, static_cast<const char*>(child->buffers[1]) + end * 4, 4);
      if (last < 0) throw EngineError(ErrorCode::Invalid, "negative UTF-8 end offset");
      columns.push_back({import(child->buffers[2], last), import(child->buffers[0], bitmap_bytes),
                         offset, 0, import(child->buffers[1], CheckedSize(end + 1, 4))});
      continue;
    }
    const auto value_bytes = type == Type::Boolean ? bitmap_bytes : CheckedSize(end, ValueBitWidth(type) / 8);
    columns.push_back({import(child->buffers[1], value_bytes),
                       import(child->buffers[0], bitmap_bytes), offset});
  }
  auto batch = MakeBatch(budget, native_schema, array->length, columns);
  // All fallible validation/allocation precedes the ownership move.
  owner->array.value = *array;
  array->release = nullptr;
  return batch;
}

void WriteArray(const Batch& batch, ArrowArray* out) {
  RequireCanonicalBatch(batch);
  if (batch.num_rows() > INT64_MAX) throw EngineError(ErrorCode::Invalid, "C Data row count overflows");
  auto state = std::make_unique<ExportedArray>(batch);
  auto columns = Columns(batch);
  state->buffers.push_back(nullptr);
  state->child_values.resize(columns.size());
  state->children.reserve(columns.size());
  for (std::size_t i = 0; i < columns.size(); ++i) {
    const auto& column = columns[i];
    if (column.offset > INT64_MAX || batch.num_rows() > INT64_MAX - column.offset) {
      throw EngineError(ErrorCode::Invalid, "C Data column offset overflows");
    }
    auto child = std::make_unique<ExportedArray>(batch);
    child->buffers = {column.validity.data(), column.values.data()};
    if (batch.schema().fields[i].type == Type::Utf8) {
      static constexpr int32_t empty = 0;
      child->buffers = {column.validity.data(),
                        column.offsets.size() ? static_cast<const void*>(column.offsets.data()) : &empty,
                        column.values.data()};
    }
    state->child_values[i] = {static_cast<int64_t>(batch.num_rows()),
                              column.validity.size() ? -1 : 0,
                              static_cast<int64_t>(column.offset),
                              static_cast<int64_t>(child->buffers.size()),
                              0,
                              child->buffers.data(),
                              nullptr,
                              nullptr,
                              ReleaseExport,
                              child.get()};
    child.release();
    state->children.push_back(&state->child_values[i]);
  }
  *out = {static_cast<int64_t>(batch.num_rows()), 0, 0, 1,
    static_cast<int64_t>(columns.size()), state->buffers.data(), state->children.data(),
    nullptr, ReleaseExport, state.get()};
  state.release();
}
}  // namespace quixote::detail::interop

namespace quixote {
Batch ImportArray(ArrowSchema* schema, ArrowArray* array) {
  auto batch = detail::interop::ReadArray(schema, array);
  detail::interop::Release(schema);
  return batch;
}
void ExportArray(const Batch& batch, ArrowSchema* schema, ArrowArray* array) {
  using namespace detail::interop;
  if (!schema || !array || schema->release || array->release) {
    throw EngineError(ErrorCode::Invalid, "C Data outputs must be empty");
  }
  Owned<ArrowSchema> new_schema; Owned<ArrowArray> new_array;
  WriteSchema(batch.schema(), &new_schema.value);
  WriteArray(batch, &new_array.value);
  new_schema.MoveTo(schema); new_array.MoveTo(array);
}
}  // namespace quixote
