// SPDX-License-Identifier: MIT
#include "c_producer.h"
#include <array>
#include <cerrno>
#include <cstring>
#include <string>

namespace {
struct S {
  std::shared_ptr<CCounts> counts;
  ArrowSchema x{}, b{};
  ArrowSchema* children[2]{&x, &b};
  // One metadata entry: k -> v. Embedded lengths are little-endian int32.
  const char metadata[14] = {1,0,0,0, 1,0,0,0, 'k', 1,0,0,0, 'v'};
};
void ReleaseSchema(ArrowSchema* schema) {
  auto* s = static_cast<S*>(schema->private_data);
  ++s->counts->schemas;
  delete s;
  schema->release = nullptr;
}
struct A {
  std::shared_ptr<CCounts> counts;
  // Unaligned values with exactly five int64 elements; no padding is promised.
  std::array<unsigned char, 41> values{};
  unsigned char validity = 0b00010111;
  unsigned char bits[2]{0b10000000, 0b00000010};
  unsigned char bool_validity[2]{0b10000000, 0b00000010};
  const void* root_buffers[1]{nullptr};
  const void* x_buffers[2]{&validity, values.data() + 1};
  const void* b_buffers[2]{bool_validity, bits};
  ArrowArray x{}, b{};
  ArrowArray* children[2]{&x, &b};
};
void ReleaseArray(ArrowArray* array) {
  auto* a = static_cast<A*>(array->private_data);
  ++a->counts->arrays;
  delete a;
  array->release = nullptr;
}
struct Stream {
  std::shared_ptr<CCounts> counts;
  bool malformed;
};
void ReleaseStream(ArrowArrayStream* stream) {
  auto* s = static_cast<Stream*>(stream->private_data);
  ++s->counts->streams;
  delete s;
  stream->release = nullptr;
}
int Schema(ArrowArrayStream* stream, ArrowSchema* out) {
  ProduceSchema(out, static_cast<Stream*>(stream->private_data)->counts);
  return 0;
}
int Next(ArrowArrayStream* stream, ArrowArray* out) {
  auto* s = static_cast<Stream*>(stream->private_data);
  const auto call = ++s->counts->pulls;
  *out = {};
  if (call > 2) return 0;
  ProduceArray(out, s->counts);
  if (s->malformed && call == 2) out->n_buffers = 3;
  return 0;
}
}  // namespace

void ProduceSchema(ArrowSchema* out, std::shared_ptr<CCounts> counts) {
  auto s = std::make_unique<S>();
  s->counts = std::move(counts);
  s->x = {"l", "x", s->metadata, ARROW_FLAG_NULLABLE, 0, nullptr, nullptr,
          [](ArrowSchema* v) { v->release = nullptr; }, nullptr};
  s->b = {"b", "b", nullptr, ARROW_FLAG_NULLABLE, 0, nullptr, nullptr,
          [](ArrowSchema* v) { v->release = nullptr; }, nullptr};
  *out = {"+s", "", s->metadata, 0, 2, s->children, nullptr, ReleaseSchema, s.get()};
  s.release();
}
void ProduceArray(ArrowArray* out, std::shared_ptr<CCounts> counts) {
  auto a = std::make_unique<A>();
  a->counts = std::move(counts);
  const int64_t values[]{10, 11, 22, 33, 44};
  std::memcpy(a->values.data() + 1, values, sizeof(values));
  a->x = {4, -1, 1, 2, 0, a->x_buffers, nullptr, nullptr,
          [](ArrowArray* v) { v->release = nullptr; }, nullptr};
  a->b = {4, -1, 6, 2, 0, a->b_buffers, nullptr, nullptr,
          [](ArrowArray* v) { v->release = nullptr; }, nullptr};
  *out = {2, 0, 1, 1, 2, a->root_buffers, a->children, nullptr, ReleaseArray, a.get()};
  a.release();
}
void ProduceStream(ArrowArrayStream* out, std::shared_ptr<CCounts> counts, bool malformed) {
  auto s = std::make_unique<Stream>(std::move(counts), malformed);
  *out = {Schema, Next, [](ArrowArrayStream*) { return "producer failure"; }, ReleaseStream, s.get()};
  s.release();
}
