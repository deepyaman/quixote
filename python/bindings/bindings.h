// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <nanobind/nanobind.h>
#include <memory>
#include <optional>
#include "quixote/interchange.h"
#include "query.h"

namespace quixote::python {
namespace nb = nanobind;
// Destructors and foreign C consumers may arrive with or without the GIL.
class WithoutGil {
 public:
  WithoutGil() : state_(PyGILState_Check() ? PyEval_SaveThread() : nullptr) {}
  ~WithoutGil() { if (state_) PyEval_RestoreThread(state_); }
 private:
  PyThreadState* state_;
};
struct PyRuntime {
  std::shared_ptr<Runtime> value;
  ~PyRuntime() { WithoutGil unlock; value.reset(); }
};
struct PySession {
  std::shared_ptr<Session> value;
  nb::dict tables;
  ~PySession() { WithoutGil unlock; value.reset(); }
};
// A Python wrapper owns one visible edge to its sources. Imported Arrow buffers
// can be shared by many plans, so their single producer edge is visited separately.
struct Sources {
  nb::object sources;
  template <class T> static int Traverse(PyObject* self, visitproc visit, void* arg) {
    Py_VISIT(Py_TYPE(self));
    if (nb::inst_ready(self)) Py_VISIT(nb::inst_ptr<T>(self)->sources.ptr());
    return 0;
  }
  template <class T> static int Clear(PyObject* self) {
    if (nb::inst_ready(self)) nb::inst_ptr<T>(self)->sources.reset();
    return 0;
  }
  template <class T> static PyType_Slot* Slots() {
    static PyType_Slot slots[] = {
      {Py_tp_traverse, reinterpret_cast<void*>(Traverse<T>)},
      {Py_tp_clear, reinterpret_cast<void*>(Clear<T>)},
      {0, nullptr}};
    return slots;
  }
};
struct PyQuery : Sources {
  std::optional<Query> value;
  std::shared_ptr<Session> session;
  PyQuery(Query query, std::shared_ptr<Session> owner, nb::object sources = {})
      : Sources{std::move(sources)}, value(std::move(query)), session(std::move(owner)) {}
  ~PyQuery() { WithoutGil unlock; value.reset(); session.reset(); }
};
struct PyStream : Sources {
  std::optional<ResultStream> value;
  std::shared_ptr<Session> session;
  bool busy = false;
  PyStream(ResultStream stream, std::shared_ptr<Session> owner, nb::object sources)
      : Sources{std::move(sources)}, value(std::move(stream)), session(std::move(owner)) {}
  ~PyStream() { WithoutGil unlock; value.reset(); session.reset(); }
};
struct PyGroupedQuery : Sources {
  Query query;
  std::shared_ptr<Session> session;
  std::vector<Expr> keys;
};
struct PyResult : Sources { Table value; };
struct PyBatch : Sources { Batch value; };
struct PyBatchIterator : Sources {
  Table value;
  size_t index = 0;
};
struct Busy {
  explicit Busy(PyStream& stream) : stream(stream) {
    if (stream.busy) throw nb::value_error("stream is already in use");
    if (!stream.value) throw nb::value_error("stream is closed or exported");
    stream.busy = true;
  }
  ~Busy() { stream.busy = false; }
  PyStream& stream;
};
std::unique_ptr<PyQuery> FromArrow(PySession& session, nb::handle input);
void BindArrowOwner(nb::module_& module);
void BindTypes(nb::module_& module);
nb::object ExportBatch(const PyBatch&, nb::handle requested_schema);
nb::object ExportResult(const PyResult&, nb::handle requested_schema);
nb::object ExportCursor(PyStream&, nb::handle requested_schema);
}  // namespace quixote::python
