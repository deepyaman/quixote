// SPDX-License-Identifier: Apache-2.0
#include "bindings.h"
#include "interchange/internal.h"
#include <cerrno>
#include <exception>
#include <nanobind/stl/unique_ptr.h>

namespace quixote::python {
namespace {
using detail::interop::Owned;
using detail::interop::Release;
struct PythonOwner {
  explicit PythonOwner(nb::handle owner) : object(owner.inc_ref().ptr()) {}
  ~PythonOwner() { nb::gil_scoped_acquire lock; Py_DECREF(object); }
  PyObject* object;
};
// Foreign buffers share one Python reference. All Python plans and results derived
// from this import visit the same node, even when just one of them remains live.
struct ProducerEdge { std::weak_ptr<PythonOwner> owner; };
int VisitProducer(PyObject* self, visitproc visit, void* arg) {
  Py_VISIT(Py_TYPE(self));
  if (nb::inst_ready(self)) {
    if (auto owner = nb::inst_ptr<ProducerEdge>(self)->owner.lock())
      Py_VISIT(owner->object);
  }
  return 0;
}
PyType_Slot producer_slots[] = {
    {Py_tp_traverse, reinterpret_cast<void*>(VisitProducer)},
    {0, nullptr}};
// Only the root is replaced; its foreign release callback still sees the exact
// struct it exported. The root also retains the Python producer.
template <class T> struct ForeignOwner {
  T original{};
  std::shared_ptr<PythonOwner> producer;
  ~ForeignOwner() { nb::gil_scoped_acquire lock; Release(&original); producer.reset(); }
  static void Free(T* value) noexcept {
    if (!value->release) return;
    value->release = nullptr;
    delete static_cast<std::shared_ptr<ForeignOwner>*>(value->private_data);
    value->private_data = nullptr;
  }
};
template <class T>
void WrapForeign(T* value, const std::shared_ptr<PythonOwner>& producer) {
  if (!value->release) return;
  auto state = std::make_shared<ForeignOwner<T>>();
  auto holder = std::make_unique<std::shared_ptr<ForeignOwner<T>>>(state);
  state->producer = producer;
  state->original = *value;
  value->release = ForeignOwner<T>::Free;
  value->private_data = holder.release();
}
// A C Data consumer may move a child array out of the exported batch.
void RetainExportSources(ArrowArray* array, const std::shared_ptr<PythonOwner>& sources) {
  for (int64_t i = 0; i < array->n_children; ++i) WrapForeign(array->children[i], sources);
  WrapForeign(array, sources);
}
template <class T> T* CapsulePointer(nb::handle capsule, const char* name) {
  auto* value = static_cast<T*>(PyCapsule_GetPointer(capsule.ptr(), name));
  if (!value) throw nb::python_error();
  if (!value->release) throw nb::value_error("Arrow capsule has already been consumed");
  return value;
}
template <class T> constexpr const char* CapsuleName();
template <> constexpr const char* CapsuleName<ArrowSchema>() { return "arrow_schema"; }
template <> constexpr const char* CapsuleName<ArrowArray>() { return "arrow_array"; }
template <> constexpr const char* CapsuleName<ArrowArrayStream>() { return "arrow_array_stream"; }
template <class T> nb::object NewCapsule() {
  auto value = std::make_unique<T>();
  auto* capsule = PyCapsule_New(value.get(), CapsuleName<T>(), [](PyObject* capsule) noexcept {
    auto* value = static_cast<T*>(PyCapsule_GetPointer(capsule, CapsuleName<T>()));
    if (!value) { PyErr_Clear(); return; }
    WithoutGil unlock;
    Release(value);
    delete value;
  });
  if (!capsule) throw nb::python_error();
  value.release();
  return nb::steal(capsule);
}
// Fresh output capsules intentionally have no release callback yet.
template <class T> T* OutputPointer(nb::handle capsule) {
  return static_cast<T*>(PyCapsule_GetPointer(capsule.ptr(), CapsuleName<T>()));
}
void CheckRequested(nb::handle schema) {
  if (!schema.is_none()) throw EngineError(ErrorCode::NotImplemented, "requested_schema is not supported");
}

struct CallbackError {
  // Stream callbacks are serialized by the imported native source.
  std::exception_ptr first;
  void Capture() noexcept { if (!first) first = std::current_exception(); }
  void Rethrow() { if (first) std::rethrow_exception(std::exchange(first, {})); }
};
struct PythonStream {
  ArrowArrayStream original{};
  bool owns = false;
  std::shared_ptr<PythonOwner> producer;
  std::shared_ptr<CallbackError> error;
  ~PythonStream() {
    nb::gil_scoped_acquire lock;
    if (owns) Release(&original);
    producer.reset();
  }
  template <class T> int Call(T* out) noexcept {
    nb::gil_scoped_acquire lock;
    *out = {};
    try {
      const int code = [&] {
        if constexpr (std::is_same_v<T, ArrowSchema>) return original.get_schema(&original, out);
        else return original.get_next(&original, out);
      }();
      if (PyErr_Occurred()) throw nb::python_error();
      if (code) { Release(out); return code; }
      WrapForeign(out, producer);
      return 0;
    } catch (...) {
      error->Capture();
      Release(out);
      return EIO;
    }
  }
  static PythonStream& Get(ArrowArrayStream* stream) { return *static_cast<PythonStream*>(stream->private_data); }
  static int Schema(ArrowArrayStream* stream, ArrowSchema* out) noexcept { return Get(stream).Call(out); }
  static int Next(ArrowArrayStream* stream, ArrowArray* out) noexcept { return Get(stream).Call(out); }
  static const char* Error(ArrowArrayStream* stream) noexcept {
    nb::gil_scoped_acquire lock;
    auto& state = Get(stream);
    if (state.error->first) return "Python Arrow producer failed";
    try { return state.original.get_last_error ? state.original.get_last_error(&state.original) : nullptr; }
    catch (...) { state.error->Capture(); return "Python Arrow producer failed"; }
  }
  static void Free(ArrowArrayStream* stream) noexcept {
    stream->release = nullptr;
    delete static_cast<PythonStream*>(stream->private_data);
    stream->private_data = nullptr;
  }
};
class PythonSource final : public BatchSource {
 public:
  explicit PythonSource(std::shared_ptr<CallbackError> error) : error_(std::move(error)) {}
  const Schema& schema() const override { return inner->schema(); }
  std::optional<Batch> Next() override {
    try { return inner->Next(); }
    catch (...) { error_->Rethrow(); throw; }
  }
  void RequestCancel() noexcept override { inner->RequestCancel(); }
  std::shared_ptr<BatchSource> inner;
 private:
  std::shared_ptr<CallbackError> error_;
};

// An exported live cursor retains its Session. A foreign consumer can call us
// with the GIL held: release it before native execution or cancellation drains.
struct CursorOwner {
  Owned<ArrowArrayStream> inner;
  std::shared_ptr<Session> session;
  std::shared_ptr<PythonOwner> sources;
  static CursorOwner& Get(ArrowArrayStream* stream) { return *static_cast<CursorOwner*>(stream->private_data); }
  static int Schema(ArrowArrayStream* stream, ArrowSchema* out) noexcept {
    WithoutGil unlock; auto& inner = Get(stream).inner.value;
    return inner.get_schema(&inner, out);
  }
  static int Next(ArrowArrayStream* stream, ArrowArray* out) noexcept {
    WithoutGil unlock; auto& inner = Get(stream).inner.value;
    auto code = inner.get_next(&inner, out);
    if (!code && out->release && Get(stream).sources) {
      try { RetainExportSources(out, Get(stream).sources); }
      catch (const std::bad_alloc&) { Release(out); return ENOMEM; }
    }
    return code;
  }
  static const char* Error(ArrowArrayStream* stream) noexcept {
    auto& inner = Get(stream).inner.value; return inner.get_last_error(&inner);
  }
  static void Free(ArrowArrayStream* stream) noexcept {
    stream->release = nullptr;
    WithoutGil unlock;
    // Release the native cursor before the last public Session owner.
    auto* state = static_cast<CursorOwner*>(stream->private_data);
    Release(&state->inner.value);
    delete state;
    stream->private_data = nullptr;
  }
};
void PublishStream(ArrowArrayStream* out, std::unique_ptr<CursorOwner> state) {
  *out = {CursorOwner::Schema, CursorOwner::Next, CursorOwner::Error, CursorOwner::Free, state.release()};
}
}  // namespace

void BindArrowOwner(nb::module_& module) {
  nb::class_<ProducerEdge>(module, "_ArrowProducer", nb::type_slots(producer_slots));
}

std::unique_ptr<PyQuery> FromArrow(PySession& session, nb::handle input) {
  if (nb::isinstance<PyResult>(input)) {
    auto& result = nb::cast<PyResult&>(input);
    return std::make_unique<PyQuery>(session.value->FromTable(result.value), session.value, result.sources);
  }
  if (nb::isinstance<PyBatch>(input)) {
    auto& batch = nb::cast<PyBatch&>(input);
    auto table = Table::FromBatches(batch.value.schema(), {batch.value});
    return std::make_unique<PyQuery>(session.value->FromTable(std::move(table)), session.value, batch.sources);
  }
  auto producer = std::make_shared<PythonOwner>(input);
  auto edge = nb::cast(ProducerEdge{producer});
  if (nb::hasattr(input, "__arrow_c_array__")) {
    nb::object pair = input.attr("__arrow_c_array__")();
    if (!PyTuple_Check(pair.ptr()) || PyTuple_GET_SIZE(pair.ptr()) != 2) {
      throw nb::type_error("__arrow_c_array__ must return (schema, array) capsules");
    }
    auto* schema = CapsulePointer<ArrowSchema>(nb::handle(PyTuple_GET_ITEM(pair.ptr(), 0)), "arrow_schema");
    auto* array = CapsulePointer<ArrowArray>(nb::handle(PyTuple_GET_ITEM(pair.ptr(), 1)), "arrow_array");
    auto state = std::make_shared<ForeignOwner<ArrowArray>>();
    auto holder = std::make_unique<std::shared_ptr<ForeignOwner<ArrowArray>>>(state);
    state->producer = producer;
    auto* pending = state.get();
    Owned<ArrowArray> wrapped;
    wrapped.value = *array;
    wrapped.value.release = ForeignOwner<ArrowArray>::Free;
    wrapped.value.private_data = holder.release();
    // Rejection leaves both capsules live. Adoption below cannot allocate.
    auto batch = ImportArray(schema, &wrapped.value);
    pending->original = *array;
    array->release = nullptr;
    return std::make_unique<PyQuery>(session.value->FromTable(Table::FromBatches(batch.schema(), {batch})), session.value, std::move(edge));
  }
  if (nb::hasattr(input, "__arrow_c_stream__")) {
    nb::object capsule = input.attr("__arrow_c_stream__")();
    auto* stream = CapsulePointer<ArrowArrayStream>(capsule, "arrow_array_stream");
    if (!stream->get_schema || !stream->get_next) throw nb::value_error("incomplete Arrow stream");
    auto error = std::make_shared<CallbackError>();
    auto source = std::make_shared<PythonSource>(error);
    auto state = std::make_unique<PythonStream>();
    state->original = *stream; state->producer = producer; state->error = error;
    auto* pending = state.get();
    Owned<ArrowArrayStream> wrapped;
    wrapped.value = {PythonStream::Schema, PythonStream::Next, PythonStream::Error, PythonStream::Free, state.release()};
    try { source->inner = ImportStream(&wrapped.value); }
    catch (...) { error->Rethrow(); throw; }
    pending->owns = true;
    stream->release = nullptr;
    return std::make_unique<PyQuery>(session.value->FromSource(std::move(source)), session.value, std::move(edge));
  }
  throw nb::type_error("input must implement __arrow_c_array__ or __arrow_c_stream__");
}
nb::object ExportBatch(const PyBatch& batch, nb::handle requested_schema) {
  CheckRequested(requested_schema);
  auto schema = NewCapsule<ArrowSchema>();
  auto array = NewCapsule<ArrowArray>();
  auto* out = OutputPointer<ArrowArray>(array);
  ExportArray(batch.value, OutputPointer<ArrowSchema>(schema), out);
  if (batch.sources.is_valid()) RetainExportSources(out, std::make_shared<PythonOwner>(batch.sources));
  return nb::make_tuple(schema, array);
}
nb::object ExportResult(const PyResult& result, nb::handle requested_schema) {
  CheckRequested(requested_schema);
  auto capsule = NewCapsule<ArrowArrayStream>();
  auto* out = OutputPointer<ArrowArrayStream>(capsule);
  if (result.sources.is_valid()) {
    auto state = std::make_unique<CursorOwner>();
    state->sources = std::make_shared<PythonOwner>(result.sources);
    ExportTable(result.value, &state->inner.value);
    PublishStream(out, std::move(state));
  } else {
    ExportTable(result.value, out);
  }
  return capsule;
}
nb::object ExportCursor(PyStream& stream, nb::handle requested_schema) {
  CheckRequested(requested_schema);
  Busy busy(stream);
  auto capsule = NewCapsule<ArrowArrayStream>();
  auto state = std::make_unique<CursorOwner>();
  state->session = stream.session;
  if (stream.sources.is_valid()) state->sources = std::make_shared<PythonOwner>(stream.sources);
  {
    WithoutGil unlock;
    ExportStream(std::move(*stream.value), &state->inner.value);
    stream.value.reset(); stream.session.reset();
  }
  PublishStream(OutputPointer<ArrowArrayStream>(capsule), std::move(state));
  stream.sources.reset();
  return capsule;
}
}  // namespace quixote::python
