// SPDX-License-Identifier: Apache-2.0
#include "bindings.h"
#include "sql_planner.h"
#include "quixote/error.h"
#ifdef QUIXOTE_WITH_PARQUET
#include "quixote/parquet.h"
#include "parquet/write.h"
#endif
#ifdef QUIXOTE_WITH_TBB
#include "quixote/tbb.h"
#endif
#include <charconv>
#include <limits>
#include <string_view>
#include <nanobind/stl/string.h>
#include <nanobind/stl/optional.h>
#include <nanobind/stl/vector.h>
#include <nanobind/stl/unique_ptr.h>

namespace quixote::python {
namespace {
using namespace nb::literals;
// A registered Arrow producer may itself own its Session.
int VisitSession(PyObject* self, visitproc visit, void* arg) {
  Py_VISIT(Py_TYPE(self));
  if (nb::inst_ready(self)) Py_VISIT(nb::inst_ptr<PySession>(self)->tables.ptr());
  return 0;
}
int ClearSession(PyObject* self) {
  if (nb::inst_ready(self)) nb::inst_ptr<PySession>(self)->tables.clear();
  return 0;
}
PyType_Slot session_slots[] = {
    {Py_tp_traverse, reinterpret_cast<void*>(VisitSession)},
    {Py_tp_clear, reinterpret_cast<void*>(ClearSession)},
    {0, nullptr}};

std::string FilePath(nb::handle input) {
  auto path = nb::steal(PyOS_FSPath(input.ptr()));
  if (!path.is_valid()) throw nb::python_error();
  if (!PyUnicode_Check(path.ptr()))
    throw nb::type_error("path must be str or os.PathLike[str]");
  auto encoded = nb::steal(PyUnicode_EncodeFSDefault(path.ptr()));
  if (!encoded.is_valid()) throw nb::python_error();
  std::string result(PyBytes_AS_STRING(encoded.ptr()), PyBytes_GET_SIZE(encoded.ptr()));
  if (result.find('\0') != std::string::npos)
    throw nb::value_error("path contains a null character");
  return result;
}

std::vector<std::string> ColumnNames(nb::handle value) {
  if (value.is_none()) return {};
  if (nb::isinstance<nb::str>(value)) return {nb::cast<std::string>(value)};
  std::vector<std::string> keys;
  if (!nb::try_cast(value, keys)) throw nb::type_error("keys must be names or sequences of names");
  return keys;
}

uint64_t Bytes(nb::handle input, const char* name = "memory_limit", bool allow_zero = false) {
  uint64_t value = 0;
  if (PyLong_Check(input.ptr()) && !PyBool_Check(input.ptr())) {
    value = PyLong_AsUnsignedLongLong(input.ptr());
    if (PyErr_Occurred()) throw nb::python_error();
  } else if (PyUnicode_Check(input.ptr())) {
    auto text = nb::cast<std::string>(input);
    auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{}) throw nb::value_error((std::string(name) + " requires an integer and KiB, MiB or GiB").c_str());
    std::string_view suffix(end, text.data() + text.size());
    if (suffix.starts_with(' ')) suffix.remove_prefix(1);
    uint64_t scale = 0;
    if (suffix == "KiB") scale = 1024;
    else if (suffix == "MiB") scale = 1024 * 1024;
    else if (suffix == "GiB") scale = 1024 * 1024 * 1024;
    else throw nb::value_error((std::string(name) + " units must be KiB, MiB or GiB").c_str());
    if (value > std::numeric_limits<uint64_t>::max() / scale) {
      PyErr_Format(PyExc_OverflowError, "%s exceeds uint64", name); throw nb::python_error();
    }
    value *= scale;
  } else throw nb::type_error((std::string(name) + " must be an integer byte count or a KiB, MiB or GiB string").c_str());
  if (!value && !allow_zero) throw nb::value_error("memory_limit must be positive");
  return value;
}
std::size_t Threads(nb::handle input) {
  if (!PyLong_Check(input.ptr()) || PyBool_Check(input.ptr())) throw nb::type_error("thread count must be an integer");
  const auto value = PyLong_AsSize_t(input.ptr());
  if (PyErr_Occurred()) throw nb::python_error();
  if (!value) throw nb::value_error("thread count must be positive");
  return value;
}
uint32_t WriterRows(nb::handle input) {
  if (!PyLong_Check(input.ptr()) || PyBool_Check(input.ptr()))
    throw nb::type_error("writer row counts must be integers");
  const auto value = PyLong_AsUnsignedLongLong(input.ptr());
  if (PyErr_Occurred()) throw nb::python_error();
  if (value > std::numeric_limits<uint32_t>::max()) {
    PyErr_SetString(PyExc_OverflowError, "writer row count exceeds uint32");
    throw nb::python_error();
  }
  return static_cast<uint32_t>(value);
}
TimestampValue TimestampLiteral(nb::handle value) {
  nb::object zone = value.attr("tzinfo");
  const bool utc = !zone.is_none();
  if (utc && (nb::cast<std::string>(nb::str(zone)) != "UTC" ||
              nb::cast<double>(value.attr("utcoffset")().attr("total_seconds")()) != 0))
    throw nb::type_error("timestamp literals require a naive or UTC datetime");
  const auto days = nb::cast<int64_t>(value.attr("toordinal")()) - 719163;
  const auto seconds = days * 86400 + nb::cast<int>(value.attr("hour")) * 3600 +
                       nb::cast<int>(value.attr("minute")) * 60 + nb::cast<int>(value.attr("second"));
  return {seconds * 1000000 + nb::cast<int>(value.attr("microsecond")), utc};
}
std::string_view BytesView(nb::handle value) {
  return {PyBytes_AS_STRING(value.ptr()), static_cast<size_t>(PyBytes_GET_SIZE(value.ptr()))};
}
Expr Literal(nb::handle input) {
  if (PyBytes_Check(input.ptr())) return LitBinary(BytesView(input));
  if (PyFloat_Check(input.ptr())) return Lit(PyFloat_AsDouble(input.ptr()));
  if (PyUnicode_Check(input.ptr())) return LitUtf8(nb::cast<std::string>(input));
  if (PyBool_Check(input.ptr())) return Lit(input.ptr() == Py_True);
  if (PyLong_Check(input.ptr())) {
    auto value = PyLong_AsLongLong(input.ptr());
    if (PyErr_Occurred()) throw nb::python_error();
    return Lit(static_cast<int64_t>(value));
  }
  auto datetime = nb::module_::import_("datetime");
  auto date = datetime.attr("date");
  if (nb::isinstance(input, datetime.attr("datetime"))) return LitTimestamp(TimestampLiteral(input));
  if (nb::isinstance(input, date)) {
    // Python ordinals start at 0001-01-01; Date32 starts at 1970-01-01.
    const auto days = nb::cast<int64_t>(date.attr("toordinal")(input)) - 719163;
    return Lit(std::chrono::sys_days{std::chrono::days{days}});
  }
  auto decimal = nb::module_::import_("decimal").attr("Decimal");
  if (nb::isinstance(input, decimal)) {
    if (!nb::cast<bool>(decimal.attr("is_finite")(input)))
      throw EngineError(ErrorCode::Invalid, "decimal literal must be finite");
    auto parts = decimal.attr("as_tuple")(input);
    auto digits = nb::cast<nb::tuple>(parts.attr("digits"));
    auto exponent = parts.attr("exponent");
    int overflow = 0;
    const auto scale = PyLong_AsLongLongAndOverflow(exponent.ptr(), &overflow);
    if (PyErr_Occurred()) throw nb::python_error();
    if (overflow > 0 || scale > 38) {
      if (nb::cast<bool>(decimal.attr("is_zero")(input))) return LitDecimal("0");
    }
    if (overflow || scale < -38 || scale > 38 || nb::len(digits) > 38)
      throw EngineError(ErrorCode::Invalid, "decimal literal exceeds supported precision or scale");
    return LitDecimal(nb::cast<std::string>(decimal.attr("__format__")(input, "f")));
  }
  throw nb::type_error("literal must be int, float, str, bytes, bool, date, datetime or Decimal");
}
Expr Expression(nb::handle input) {
  return nb::isinstance<Expr>(input) ? nb::cast<Expr>(input) : Literal(input);
}
ExecutionOptions Options(nb::handle memory, nb::handle contexts) {
  ExecutionOptions options;
  if (!memory.is_none()) options.memory_limit = Bytes(memory);
  if (!contexts.is_none()) options.max_contexts = Threads(contexts);
  return options;
}
void CheckSignals() {
  if (PyErr_CheckSignals() != 0) throw nb::python_error();
}
template <class Operation, class Finish>
auto Wait(Operation& operation, Finish finish) {
  try {
    CheckSignals();
    for (;;) {
      bool ready;
      { WithoutGil unlock; ready = operation.WaitFor(std::chrono::milliseconds(50)); }
      CheckSignals();
      if (ready) break;
    }
    auto value = [&] { WithoutGil unlock; return finish(); }();
    CheckSignals();
    return value;
  } catch (...) {
    // Keep the original Python exception (including SIGINT) through the drain.
    auto first = std::current_exception();
    { WithoutGil unlock; try { operation.Close(); } catch (...) {} }
    std::rethrow_exception(first);
  }
}
void Close(PyStream& stream) {
  if (stream.busy) throw nb::value_error("stream is already in use");
  if (!stream.value) return;
  Busy busy(stream);
  {
    WithoutGil unlock;
    stream.value->Close(); stream.value.reset(); stream.session.reset();
  }
  stream.sources.reset();
}
// Keep translator payloads in interpreter-owned state, so deleting a module
// reference cannot invalidate a translator registered with nanobind.
void RegisterErrors(nb::module_& module) {
  nb::object resource = nb::steal(PyErr_NewException("quixote.ResourceLimitError", PyExc_MemoryError, nullptr));
  if (!resource.is_valid()) throw nb::python_error();
  nb::object cancelled = nb::steal(PyErr_NewException("quixote.CancelledError", PyExc_RuntimeError, nullptr));
  if (!cancelled.is_valid()) throw nb::python_error();
  resource.attr("__doc__") = "Query or admission memory budget exhausted; a MemoryError subclass.";
  cancelled.attr("__doc__") = "Query cancelled; accepted work is drained before the error is returned.";
  module.attr("ResourceLimitError") = resource;
  module.attr("CancelledError") = cancelled;
  auto types = nb::make_tuple(resource, cancelled);
  auto* state = PyInterpreterState_GetDict(PyInterpreterState_Get());
  if (!state || PyDict_SetItemString(state, "quixote.exception_types", types.ptr()) < 0) throw nb::python_error();
  nb::register_exception_translator([](const std::exception_ptr& error, void* payload) {
    try { std::rethrow_exception(error); }
    catch (const EngineError& e) {
      auto* types = static_cast<PyObject*>(payload);
      PyObject* type = PyExc_RuntimeError;
      switch (e.code()) {
        case ErrorCode::Invalid: type = PyExc_ValueError; break;
        case ErrorCode::Type: type = PyExc_TypeError; break;
        case ErrorCode::ResourceLimit: type = PyTuple_GET_ITEM(types, 0); break;
        case ErrorCode::Cancelled: type = PyTuple_GET_ITEM(types, 1); break;
        case ErrorCode::IO: type = PyExc_OSError; break;
        case ErrorCode::NotImplemented: type = PyExc_NotImplementedError; break;
        case ErrorCode::Internal: break;
      }
      PyErr_SetString(type, e.what());
    }
  }, types.ptr());
}
}  // namespace

void Bind(nb::module_& module) {
  RegisterErrors(module);
  BindTypes(module);
  BindArrowOwner(module);
  nb::class_<PyRuntime>(module, "Runtime", "Shared CPU/I/O workers and admission budget. Close explicitly or use a with block.\n\nThread counts are positive integers. memory_limit accepts integer bytes or a\nKiB/MiB/GiB string. Caller-held output can exceed this admission limit.")
    .def("__init__", [](PyRuntime* self, nb::handle cpu, nb::handle io, nb::handle memory,
                        const std::string& executor, nb::handle directory, nb::handle max_spill) {
      auto options = RuntimeOptions{Threads(cpu), Threads(io), Bytes(memory)};
      if (!directory.is_none()) options.spill_directory = FilePath(directory);
      options.max_spill_bytes = Bytes(max_spill, "max_spill_bytes", true);
      WithoutGil unlock;
      if (executor == "thread_pool") new (self) PyRuntime{Runtime::Make(options)};
      else if (executor == "tbb") {
#ifdef QUIXOTE_WITH_TBB
        new (self) PyRuntime{MakeTbbRuntime(options)};
#else
        throw EngineError(ErrorCode::NotImplemented, "Quixote was built without the TBB executor");
#endif
      } else throw EngineError(ErrorCode::Invalid, "unknown CPU executor: " + executor);
    }, nb::kw_only(), "cpu_threads"_a = 1, "io_threads"_a = 1, "memory_limit"_a = "512 MiB",
       "cpu_executor"_a = "thread_pool", "spill_directory"_a = nb::none(), "max_spill_bytes"_a = 0)
    .def("close", [](PyRuntime& self) { WithoutGil unlock; self.value->Close(); })
    .def("stats", [](const PyRuntime& self) {
      auto stats = self.value->stats(); nb::dict out;
      out["active_reserved_bytes"] = stats.active_reserved_bytes;
      out["working_live_bytes"] = stats.working_live_bytes;
      out["held_bytes"] = stats.held_bytes;
      out["peak_working_bytes"] = stats.peak_working_bytes;
      out["peak_reserved_bytes"] = stats.peak_reserved_bytes;
      out["peak_held_bytes"] = stats.peak_held_bytes;
      out["imported_logical_bytes"] = stats.imported_logical_bytes;
      out["metadata_logical_bytes"] = stats.metadata_logical_bytes;
      out["spilled_bytes"] = stats.spilled_bytes;
      out["peak_spilled_bytes"] = stats.peak_spilled_bytes;
      out["total_spilled_bytes"] = stats.total_spilled_bytes;
      return out;
    }, "Current byte counts and lifetime peaks for reserved, working and caller-held memory.")
    .def("__enter__", [](PyRuntime& self) -> PyRuntime& { return self; }, nb::rv_policy::reference_internal)
    .def("__exit__", [](PyRuntime& self, nb::handle, nb::handle, nb::handle) { WithoutGil unlock; self.value->Close(); }, nb::arg().none(), nb::arg().none(), nb::arg().none());
  nb::class_<PySession>(module, "Session", nb::type_slots(session_slots), "Build queries on an explicit Runtime. query_memory_limit is the per-query default.\n\nClose cancels and drains this session's work. Retained results stay usable.")
    .def("__init__", [](PySession* self, PyRuntime& runtime, nb::handle memory) {
      const auto limit = Bytes(memory);
      auto session = std::shared_ptr<Session>(new Session(runtime.value, limit), [](Session* session) {
        WithoutGil unlock; delete session;
      });
      new (self) PySession{std::move(session)};
    }, "runtime"_a, nb::kw_only(), "query_memory_limit"_a = "128 MiB")
    .def("register", [](PySession& self, std::string name, nb::object source) {
      const auto key = sql::Fold(name);
      self.tables[nb::str(key.data(), key.size())] = std::move(source);
    }, "name"_a, "source"_a)
    .def("sql", [](PySession& self, const std::string& statement, nb::dict tables) {
      auto select = sql::Parse(statement);
      nb::dict sources;
      sources.update(self.tables);
      for (auto [key, source] : tables) {
        auto name = sql::Fold(nb::cast<std::string>(key));
        sources[nb::str(name.data(), name.size())] = source;
      }
      nb::list origins;
      auto lookup = [&](const std::string& name) -> std::optional<Query> {
        nb::gil_scoped_acquire lock;
        nb::str key(name.data(), name.size());
        if (!sources.contains(key)) return {};
        nb::object source = sources[key];
        if (nb::isinstance<PyQuery>(source)) {
          auto& query = nb::cast<PyQuery&>(source);
          if (query.session != self.value) sql::Fail(select.pos, "table belongs to another session: " + name);
          if (query.sources.is_valid()) origins.append(query.sources);
          return *query.value;
        }
        if (PyUnicode_Check(source.ptr()) || nb::hasattr(source, "__fspath__")) {
#ifdef QUIXOTE_WITH_PARQUET
          auto path = FilePath(source);
          WithoutGil unlock;
          return ScanParquet(*self.value, path);
#else
          throw EngineError(ErrorCode::NotImplemented, "Quixote was built without Parquet support");
#endif
        }
        auto query = FromArrow(self, source);
        if (query->sources.is_valid()) origins.append(query->sources);
        return *query->value;
      };
      auto query = [&] { WithoutGil unlock; return sql::Plan(*self.value, select, lookup); }();
      nb::object owners;
      if (origins.size() == 1) owners = origins[0];
      else if (origins.size() > 1) owners = std::move(origins);
      return std::make_unique<PyQuery>(std::move(query), self.value, std::move(owners));
    }, "query"_a, "tables"_a = nb::dict())
    .def("from_arrow", FromArrow, "input"_a,
         "Import an Arrow PyCapsule array/stream producer without requiring PyArrow.\nArray inputs can execute repeatedly; imported streams admit one execution.\nQuixote Result/Batch inputs reuse their immutable owners.")
    .def("scan_parquet", [](PySession& self, nb::handle path,
                           std::optional<std::vector<std::string>> columns) -> std::unique_ptr<PyQuery> {
#ifdef QUIXOTE_WITH_PARQUET
      const auto native_path = FilePath(path);
      WithoutGil unlock;
      return std::make_unique<PyQuery>(ScanParquet(*self.value, native_path, std::move(columns)), self.value);
#else
      throw EngineError(ErrorCode::NotImplemented, "Quixote was built without Parquet support");
#endif
    }, "path"_a, nb::kw_only(), "columns"_a = nb::none(),
       "Plan a local Parquet scan from str or PathLike[str]. columns limits input fields.\nMetadata is read during planning; data reads and decode run on execution.")
    .def("cancel", [](PySession& self) { WithoutGil unlock; self.value->Cancel(); })
    .def("close", [](PySession& self) { self.tables.clear(); WithoutGil unlock; self.value->Close(); })
    .def("__enter__", [](PySession& self) -> PySession& { return self; }, nb::rv_policy::reference_internal)
    .def("__exit__", [](PySession& self, nb::handle, nb::handle, nb::handle) { self.tables.clear(); WithoutGil unlock; self.value->Close(); }, nb::arg().none(), nb::arg().none(), nb::arg().none());
  nb::class_<Expr>(module, "Expr", "Lazy native expression. Use &, | and ~ for booleans, with parentheses around comparisons.\n\nExpressions have no Python truth value. Types and field names bind when added\nto a query; arithmetic/comparison operands do not receive implicit casts.")
    .def("__add__", [](const Expr& self, nb::handle other) { return self.Add(Expression(other)); }, nb::is_operator())
    .def("__radd__", [](const Expr& self, nb::handle other) { return Expression(other).Add(self); }, nb::is_operator())
    .def("__sub__", [](const Expr& self, nb::handle other) { return self.Subtract(Expression(other)); }, nb::is_operator())
    .def("__rsub__", [](const Expr& self, nb::handle other) { return Expression(other).Subtract(self); }, nb::is_operator())
    .def("__truediv__", [](const Expr& self, nb::handle other) { return self.Divide(Expression(other)); }, nb::is_operator())
    .def("__rtruediv__", [](const Expr& self, nb::handle other) { return Expression(other).Divide(self); }, nb::is_operator())
    .def("__neg__", &Expr::Negate, nb::is_operator())
    .def("cast", &Expr::Cast, "type"_a)
    .def("year", &Expr::Year)
    .def("month", &Expr::Month)
    .def("day", &Expr::Day)
    .def("date_add_days", [](const Expr& self, nb::handle days) { return self.DateAddDays(Expression(days)); }, "days"_a)
    .def("date_diff_days", [](const Expr& self, nb::handle start) { return self.DateDiffDays(Expression(start)); }, "start"_a)
    .def("length", &Expr::Length)
    .def("byte_length", &Expr::ByteLength)
    .def("lower", &Expr::Lower)
    .def("upper", &Expr::Upper)
    .def("trim", &Expr::Trim)
    .def("ltrim", &Expr::LTrim)
    .def("rtrim", &Expr::RTrim)
    .def("concat", [](const Expr& self, nb::handle other) { return self.Concat(Expression(other)); }, "other"_a)
    .def("starts_with", &Expr::StartsWith, "prefix"_a)
    .def("ends_with", &Expr::EndsWith, "suffix"_a)
    .def("contains", &Expr::Contains, "needle"_a)
    .def("like", &Expr::Like, "pattern"_a)
    .def("substr", &Expr::Substr, "start_1based"_a, "length"_a)
    .def("is_in", [](const Expr& self, nb::sequence items) {
      std::vector<InValue> values;
      values.reserve(nb::len(items));
      for (auto item : items) {
        if (item.is_none()) values.emplace_back(std::monostate{});
        else if (PyBytes_Check(item.ptr())) values.emplace_back(BinaryValue{std::string(BytesView(item))});
        else if (PyUnicode_Check(item.ptr())) values.emplace_back(nb::cast<std::string>(item));
        else if (PyLong_Check(item.ptr()) && !PyBool_Check(item.ptr())) {
          auto n = PyLong_AsLongLong(item.ptr());
          if (PyErr_Occurred()) throw nb::python_error();
          values.emplace_back(static_cast<int64_t>(n));
        } else if (nb::isinstance(item, nb::module_::import_("datetime").attr("datetime")))
          values.emplace_back(TimestampLiteral(item));
        else throw nb::type_error("is_in expects integers, strings, bytes, datetimes or None");
      }
      return self.IsIn(std::move(values));
    }, "values"_a)
    .def("avg", &Expr::Avg)
    .def("min", &Expr::Min)
    .def("max", &Expr::Max)
    .def("__mul__", [](const Expr& self, nb::handle other) { return self.Multiply(Expression(other)); }, nb::is_operator())
    .def("__rmul__", [](const Expr& self, nb::handle other) { return Expression(other).Multiply(self); }, nb::is_operator())
    .def("__lt__", [](const Expr& self, nb::handle other) { return self.Less(Expression(other)); }, nb::is_operator())
    .def("__gt__", [](const Expr& self, nb::handle other) { return Expression(other).Less(self); }, nb::is_operator())
    .def("__le__", [](const Expr& self, nb::handle other) { return self.LessEqual(Expression(other)); }, nb::is_operator())
    .def("__ge__", [](const Expr& self, nb::handle other) { return Expression(other).LessEqual(self); }, nb::is_operator())
    .def("__eq__", [](const Expr& self, nb::handle other) { return self.Equal(Expression(other)); }, nb::is_operator())
    .def("__ne__", [](const Expr& self, nb::handle other) { return self.NotEqual(Expression(other)); }, nb::is_operator())
    .def("__and__", [](const Expr& self, nb::handle other) { return self.And(Expression(other)); }, nb::is_operator())
    .def("__rand__", [](const Expr& self, nb::handle other) { return Expression(other).And(self); }, nb::is_operator())
    .def("__or__", [](const Expr& self, nb::handle other) { return self.Or(Expression(other)); }, nb::is_operator())
    .def("__ror__", [](const Expr& self, nb::handle other) { return Expression(other).Or(self); }, nb::is_operator())
    .def("__invert__", &Expr::Not, nb::is_operator())
    .def("is_null", &Expr::IsNull, "Test for null; returns a non-null boolean expression. Argument failures propagate.")
    .def("is_not_null", &Expr::IsNotNull, "Test for a non-null value; returns a non-null boolean expression.")
    .def("__bool__", [](const Expr&) -> bool { throw nb::type_error("expressions have no truth value; pass them to filter or select"); })
    .def("sum", &Expr::Sum, "Sum numeric values, ignoring nulls. Empty/all-null input returns null.")
    .def("count", &Expr::Count, "Count non-null values, including false booleans. Empty input returns zero.")
    .def("lag", [](const Expr& e, int64_t offset, nb::handle value) {
      return e.Lag(offset, value.is_none() ? std::nullopt : std::optional(Literal(value)));
    }, "offset"_a = 1, "default"_a = nb::none())
    .def("lead", [](const Expr& e, int64_t offset, nb::handle value) {
      return e.Lead(offset, value.is_none() ? std::nullopt : std::optional(Literal(value)));
    }, "offset"_a = 1, "default"_a = nb::none())
    .def("alias", &Expr::Alias, "name"_a, "Name this output expression.");
  module.def("if_else", [](nb::handle cond, nb::handle then_expr, nb::handle else_expr) {
    return IfElse(Expression(cond), Expression(then_expr), Expression(else_expr));
  }, "cond"_a, "then_expr"_a, "else_expr"_a);
  module.def("col", Col, "name"_a, "Reference an input column by its exact name; binding validates it.");
  module.def("lit", Literal, "value"_a, "Create a scalar literal. Use bytes for binary and a naive or UTC datetime for timestamps.");
  module.def("row_number", RowNumber);
  module.def("rank", Rank);
  module.def("dense_rank", DenseRank);
  nb::class_<SortKey>(module, "SortKey")
    .def(nb::init<std::string, bool, bool>(), "name"_a, nb::kw_only(),
         "descending"_a = false, "nulls_first"_a = false);
  module.def("count_rows", CountRows, "Count selected rows, including null values. Empty input returns zero.");
  nb::class_<PyQuery>(module, "Query", nb::type_slots(Sources::Slots<PyQuery>()), "Immutable bound query. Plan methods return new queries; collect/stream/sink execute them.\n\nArray inputs are reusable; imported stream inputs admit one execution. Inspect\nschema or explain without pulling source batches.")
    .def_prop_ro("schema", [](const PyQuery& self) -> Schema { return self.value->schema(); },
                 "Independent output schema snapshot; does not execute or retain output buffers.")
    .def("filter", [](const PyQuery& self, Expr predicate) {
      return std::make_unique<PyQuery>(self.value->Filter(std::move(predicate)), self.session, self.sources);
    }, "predicate"_a, "Keep valid true rows. False and null predicate values are discarded.")
    .def("select", [](const PyQuery& self, nb::args expressions) {
      std::vector<Expr> selected; selected.reserve(expressions.size());
      for (nb::handle expression : expressions)
        selected.push_back(PyUnicode_Check(expression.ptr()) ? Col(nb::cast<std::string>(expression))
                                                             : Expression(expression));
      return std::make_unique<PyQuery>(self.value->Select(std::move(selected)), self.session, self.sources);
    }, "Project column names, expressions or scalar literals. Alias computed columns for stable names.\nReductions must be top-level and cannot be mixed with row expressions.")
    .def("group_by", [](const PyQuery& self, nb::args expressions) {
      std::vector<Expr> keys; keys.reserve(expressions.size());
      for (nb::handle key : expressions)
        keys.push_back(PyUnicode_Check(key.ptr()) ? Col(nb::cast<std::string>(key)) : Expression(key));
      return PyGroupedQuery{{self.sources}, *self.value, self.session, std::move(keys)};
    }, "Group by integer, Float64, UTF-8, boolean or Date32 expressions, then call agg.\nNull keys group together; output order is unspecified. Group state must fit the query budget.")
    .def("join", [](const PyQuery& self, const PyQuery& other, nb::object on, nb::object left_on,
                    nb::object right_on, std::string how, std::optional<Expr> filter, std::string suffix) {
      if (!on.is_none() && (!left_on.is_none() || !right_on.is_none()))
        throw nb::value_error("use on or left_on and right_on");
      JoinType type;
      if (how == "inner") type = JoinType::Inner;
      else if (how == "left") type = JoinType::Left;
      else if (how == "right") type = JoinType::Right;
      else if (how == "full") type = JoinType::Full;
      else if (how == "semi") type = JoinType::LeftSemi;
      else if (how == "anti") type = JoinType::LeftAnti;
      else if (how == "cross") type = JoinType::Cross;
      else throw nb::value_error("unknown join type");
      auto left = ColumnNames(on.is_none() ? left_on : on);
      auto right = ColumnNames(on.is_none() ? right_on : on);
      auto owners = self.sources.is_valid() ? self.sources : other.sources;
      if (self.sources.is_valid() && other.sources.is_valid() && !self.sources.is(other.sources))
        owners = nb::make_tuple(self.sources, other.sources);
      return std::make_unique<PyQuery>(self.value->Join(*other.value, std::move(left), std::move(right),
          type, std::move(filter), std::move(suffix)), self.session, std::move(owners));
    }, "other"_a, "on"_a = nb::none(), nb::kw_only(), "left_on"_a = nb::none(),
       "right_on"_a = nb::none(), "how"_a = "inner", "filter"_a = nb::none(), "suffix"_a = "_right")
    .def("limit", [](const PyQuery& self, nb::handle rows) {
      if (!PyLong_Check(rows.ptr()) || PyBool_Check(rows.ptr()))
        throw nb::type_error("limit rows must be a nonnegative integer");
      const auto count = PyLong_AsUnsignedLongLong(rows.ptr());
      if (PyErr_Occurred()) throw nb::python_error();
      return std::make_unique<PyQuery>(self.value->Limit(count), self.session, self.sources);
    }, "n"_a, "Keep the first n rows in source order; grouped order is unspecified.\nZero preserves the schema without pulling input. Earlier operators execute before the limit.")
    .def("window", [](const PyQuery& self, nb::args expressions, nb::object partition_by, nb::object order_by) {
      std::vector<Expr> functions;
      for (auto expr : expressions) functions.push_back(nb::cast<Expr>(expr));
      std::vector<SortKey> keys;
      auto add_key = [&](nb::handle key) {
        if (nb::isinstance<nb::str>(key)) keys.push_back({nb::cast<std::string>(key)});
        else if (nb::isinstance<SortKey>(key)) keys.push_back(nb::cast<SortKey>(key));
        else throw nb::type_error("window order keys must be names or SortKey objects");
      };
      if (nb::isinstance<nb::str>(order_by) || nb::isinstance<SortKey>(order_by)) add_key(order_by);
      else if (!order_by.is_none()) for (auto key : nb::iter(order_by)) add_key(key);
      return std::make_unique<PyQuery>(self.value->Window(ColumnNames(partition_by),
          std::move(keys), std::move(functions)), self.session, self.sources);
    }, "expressions"_a, nb::kw_only(), "partition_by"_a = nb::none(), "order_by"_a = nb::none(),
       "Append named window functions over a partition and optional ordering.")
    .def("sort", [](const PyQuery& self, nb::args names, nb::object descending, bool nulls_first) {
      std::vector<SortKey> keys;
      for (nb::handle name : names) {
        if (!PyUnicode_Check(name.ptr())) throw nb::type_error("sort keys must be column names");
        keys.push_back({nb::cast<std::string>(name), false, nulls_first});
      }
      if (PyBool_Check(descending.ptr())) {
        for (auto& key : keys) key.descending = descending.ptr() == Py_True;
      } else {
        nb::object directions = nb::steal(PySequence_Fast(descending.ptr(), "descending must be a bool or a sequence of bools"));
        if (!directions.is_valid()) throw nb::python_error();
        if (static_cast<std::size_t>(PySequence_Fast_GET_SIZE(directions.ptr())) != keys.size())
          throw nb::value_error("descending must have one bool per sort key");
        for (std::size_t i = 0; i < keys.size(); ++i) {
          auto* direction = PySequence_Fast_GET_ITEM(directions.ptr(), i);
          if (!PyBool_Check(direction)) throw nb::type_error("descending must contain only bools");
          keys[i].descending = direction == Py_True;
        }
      }
      return std::make_unique<PyQuery>(self.value->Sort(std::move(keys)), self.session, self.sources);
    }, "by"_a, nb::kw_only(), "descending"_a = false, "nulls_first"_a = false,
       "Stable sort by column names. A sequence of directions must match the keys.\nConsumes all input before output. Sort state and engine-owned buffers must fit the query budget; no spilling.")
    .def("explain", [](const PyQuery& self) { return self.value->Explain(); },
         "Describe the bound plan without pulling source batches.")
    .def("sink_parquet", [](const PyQuery& self, nb::handle path,
                            const std::string& compression, nb::typed<nb::handle, int> row_group_rows,
                            nb::typed<nb::handle, int> page_rows, bool overwrite, nb::handle memory, nb::handle contexts) {
#ifdef QUIXOTE_WITH_PARQUET
      const auto native_path = FilePath(path);
      CheckSignals(); const auto execution = Options(memory, contexts);
      ParquetWriteOptions options{.row_group_rows = WriterRows(row_group_rows),
                                 .page_rows = WriterRows(page_rows), .overwrite = overwrite};
      if (compression == "uncompressed") options.compression = ParquetCompression::Uncompressed;
      else if (compression == "snappy") options.compression = ParquetCompression::Snappy;
      else if (compression == "gzip") options.compression = ParquetCompression::Gzip;
      else if (compression == "lz4") options.compression = ParquetCompression::Lz4Raw;
      else if (compression != "zstd") throw nb::value_error("compression must be zstd, snappy, lz4, gzip or uncompressed");
      auto operation = [&] {
        WithoutGil unlock;
        using namespace detail::parquet_write;
        return StartWrite(*self.value, OpenWriteFile(native_path, overwrite), options, execution);
      }();
      Wait(operation, [&] { operation.Finish(); return 0; });
#else
      throw EngineError(ErrorCode::NotImplemented, "Quixote was built without Parquet support");
#endif
    }, "path"_a, nb::kw_only(), "compression"_a = "zstd", "row_group_rows"_a = 131072,
       "page_rows"_a = 8192, "overwrite"_a = false, "memory_limit"_a = nb::none(), "max_contexts"_a = nb::none(),
       "Execute a bounded local Parquet write. compression is zstd, snappy, lz4, gzip or uncompressed.\nPaths accept str/PathLike[str]; overwrite is explicit. Waits for footer/close\nand removes a newly created partial output on failure.")
    .def("collect", [](const PyQuery& self, nb::handle memory, nb::handle contexts) {
      CheckSignals(); const auto options = Options(memory, contexts);
      auto collection = [&] { WithoutGil unlock; return detail::QueryAccess::StartCollect(*self.value, options); }();
      return PyResult{{self.sources}, Wait(collection, [&] { return collection.Finish(); })};
    }, nb::kw_only(), "memory_limit"_a = nb::none(), "max_contexts"_a = nb::none(),
       "Execute and retain a Result. Complete output must fit the query working budget.\nmemory_limit overrides the session default; max_contexts is a positive CPU-context cap.\nUse stream() when the output would not fit. Python waits are interruptible.")
    .def("stream", [](const PyQuery& self, nb::handle memory, nb::handle contexts) {
      CheckSignals(); const auto options = Options(memory, contexts);
      auto stream = [&] { WithoutGil unlock; return self.value->Stream(options); }();
      return std::make_unique<PyStream>(std::move(stream), self.session, self.sources);
    }, nb::kw_only(), "memory_limit"_a = nb::none(), "max_contexts"_a = nb::none(),
       "Start bounded batch production. Iterate the single cursor or export it through Arrow.\nRetaining delivered batches does not block later pulls. Close or use a with block.\nmemory_limit and max_contexts have the same meaning as in collect().");
  auto query_type = module.attr("Query");
  query_type.attr("write_parquet") = query_type.attr("sink_parquet");
  nb::class_<PyGroupedQuery>(module, "GroupedQuery", nb::type_slots(Sources::Slots<PyGroupedQuery>()), "Grouped query builder; agg binds its reductions and returns a Query.")
    .def("agg", [](const PyGroupedQuery& self, nb::args expressions) {
      std::vector<Expr> aggregates; aggregates.reserve(expressions.size());
      for (nb::handle expression : expressions) aggregates.push_back(Expression(expression));
      return std::make_unique<PyQuery>(self.query.GroupBy(self.keys, std::move(aggregates)), self.session, self.sources);
    }, "Aggregate sum/count/count_rows expressions. No arguments returns distinct keys.");
  nb::class_<PyResult>(module, "Result", nb::type_slots(Sources::Slots<PyResult>()), "Immutable retained table. Batch iterators and Arrow stream exports are independent and repeatable.\nThe result and its batches remain usable after session/runtime close.")
    .def_prop_ro("num_rows", [](const PyResult& self) { return self.value.num_rows(); })
    .def_prop_ro("schema", [](const PyResult& self) { return self.value.schema(); })
    .def("iter_batches", [](const PyResult& self) {
      return PyBatchIterator{{self.sources}, self.value};
    }, "Iterate immutable batches from the beginning. The iterator retains this result;\neach returned batch owns its storage independently.")
    .def("__arrow_c_stream__", ExportResult, "requested_schema"_a = nb::none());
  nb::class_<PyBatchIterator>(module, "_BatchIterator", nb::type_slots(Sources::Slots<PyBatchIterator>()))
    .def("__iter__", [](PyBatchIterator& self) -> PyBatchIterator& { return self; }, nb::rv_policy::reference_internal)
    .def("__next__", [](PyBatchIterator& self) {
      auto batches = self.value.batches();
      if (self.index == batches.size()) throw nb::stop_iteration();
      return PyBatch{{self.sources}, batches[self.index++]};
    });
  nb::class_<PyBatch>(module, "Batch", nb::type_slots(Sources::Slots<PyBatch>()), "Immutable batch with schema, row count and Arrow C Data export. Retains its own storage.")
    .def_prop_ro("num_rows", [](const PyBatch& self) { return self.value.num_rows(); })
    .def_prop_ro("schema", [](const PyBatch& self) { return self.value.schema(); })
    .def("__arrow_c_array__", ExportBatch, "requested_schema"_a = nb::none());
  nb::class_<PyStream>(module, "Stream", nb::type_slots(Sources::Slots<PyStream>()), "Single-consumer batch cursor. Close or use a with block to cancel/drain unfinished work.\nArrow stream export transfers the cursor; retained batches remain valid.")
    .def_prop_ro("schema", [](PyStream& self) -> Schema {
      Busy busy(self);
      return self.value->schema();
    })
    .def("__iter__", [](PyStream& self) -> PyStream& { return self; }, nb::rv_policy::reference_internal)
    .def("__next__", [](PyStream& self) {
      Busy busy(self);
      auto batch = Wait(*self.value, [&] { return self.value->Next(); });
      if (!batch) throw nb::stop_iteration();
      return PyBatch{{self.sources}, *batch};
    })
    .def("close", Close)
    .def("__enter__", [](PyStream& self) -> PyStream& { return self; }, nb::rv_policy::reference_internal)
    .def("__exit__", [](PyStream& self, nb::handle, nb::handle, nb::handle) { Close(self); }, nb::arg().none(), nb::arg().none(), nb::arg().none())
    .def("__arrow_c_stream__", ExportCursor, "requested_schema"_a = nb::none());
}
}  // namespace quixote::python
NB_MODULE(_native, module) {
  module.doc() = "Quixote native bindings.";
  module.attr("__version__") = QUIXOTE_VERSION;
  quixote::python::Bind(module);
}
