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
  ~PySession() { WithoutGil unlock; value.reset(); }
};
struct PyQuery {
  std::optional<Query> value;
  std::shared_ptr<Session> session;
  PyQuery(Query query, std::shared_ptr<Session> owner)
      : value(std::move(query)), session(std::move(owner)) {}
  ~PyQuery() { WithoutGil unlock; value.reset(); session.reset(); }
};
struct PyStream {
  std::optional<ResultStream> value;
  std::shared_ptr<Session> session;
  std::shared_ptr<detail::ProfileCompletion> completion;
  bool busy = false;
  PyStream(ResultStream stream, std::shared_ptr<Session> owner)
      : value(std::move(stream)), session(std::move(owner)), completion(detail::QueryAccess::Completion(*value)) {}
  ~PyStream() { WithoutGil unlock; value.reset(); session.reset(); }
};
struct PyGroupedQuery {
  PyGroupedQuery(Query value, std::shared_ptr<Session> owner, std::vector<Expr> keys)
      : query(std::move(value), std::move(owner)), keys(std::move(keys)) {}
  PyQuery query;
  std::vector<Expr> keys;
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
void BindTypes(nb::module_& module);
nb::object ExportBatch(const Batch&, nb::handle requested_schema);
nb::object ExportResult(const Table&, nb::handle requested_schema);
nb::object ExportCursor(PyStream&, nb::handle requested_schema);
}  // namespace quixote::python
