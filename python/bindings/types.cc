// SPDX-License-Identifier: Apache-2.0
#include "bindings.h"
#include "quixote/error.h"
#include <limits>
#include <nanobind/stl/string.h>

namespace quixote::python {
namespace {
using namespace nb::literals;

int DecimalParameter(nb::handle input) {
  if (!PyLong_Check(input.ptr()) || PyBool_Check(input.ptr()))
    throw nb::type_error("decimal precision and scale must be integers");
  const auto value = PyLong_AsLongLong(input.ptr());
  if (PyErr_Occurred()) throw nb::python_error();
  if (value < std::numeric_limits<int>::min() || value > std::numeric_limits<int>::max()) {
    PyErr_SetString(PyExc_OverflowError, "decimal parameter exceeds int");
    throw nb::python_error();
  }
  return static_cast<int>(value);
}

nb::tuple MetadataTuple(const Metadata& metadata) {
  auto result = nb::steal<nb::tuple>(PyTuple_New(metadata.size()));
  if (!result.is_valid()) throw nb::python_error();
  for (std::size_t i = 0; i < metadata.size(); ++i) {
    const auto& [key, value] = metadata[i];
    auto pair = nb::make_tuple(nb::bytes(key.data(), key.size()),
                               nb::bytes(value.data(), value.size()));
    PyTuple_SET_ITEM(result.ptr(), i, pair.release().ptr());
  }
  return result;
}

std::string TypeName(Type type) {
  switch (type.id()) {
    case TypeId::Timestamp: return type == Type::TimestampUtc() ? "timestamp(us, UTC)" : "timestamp(us)";
    case TypeId::kDate64: return "date64";
    case TypeId::kLargeUtf8: return "large_utf8";
    case TypeId::kLargeBinary: return "large_binary";
    case TypeId::Binary: return "binary";
    case TypeId::Int8: return "int8";
    case TypeId::Int16: return "int16";
    case TypeId::UInt8: return "uint8";
    case TypeId::UInt16: return "uint16";
    case TypeId::UInt32: return "uint32";
    case TypeId::UInt64: return "uint64";
    case TypeId::Int32: return "int32";
    case TypeId::Float32: return "float32";
    case TypeId::Float64: return "float64";
    case TypeId::Utf8: return "utf8";
    case TypeId::Int64: return "int64";
    case TypeId::Boolean: return "boolean";
    case TypeId::Date32: return "date32";
    case TypeId::Decimal128:
      return "decimal128(" + std::to_string(type.precision()) + ", " +
             std::to_string(type.scale()) + ")";
  }
  throw EngineError(ErrorCode::Internal, "invalid type descriptor");
}

std::string FieldName(const Field& field) {
  const auto name = nb::cast<std::string>(nb::repr(nb::cast(field.name)));
  return "Field(" + name + ", " + TypeName(field.type) + ", nullable=" +
         (field.nullable ? "True)" : "False)");
}
}  // namespace

void BindTypes(nb::module_& module) {
  nb::enum_<TypeId>(module, "TypeId", "Supported scalar type kinds; decimal parameters belong to Type.")
    .value("Int8", TypeId::Int8)
    .value("Int16", TypeId::Int16)
    .value("UInt8", TypeId::UInt8)
    .value("UInt16", TypeId::UInt16)
    .value("UInt32", TypeId::UInt32)
    .value("UInt64", TypeId::UInt64)
    .value("Int32", TypeId::Int32)
    .value("Float32", TypeId::Float32)
    .value("Float64", TypeId::Float64)
    .value("Timestamp", TypeId::Timestamp)
    .value("DATE64", TypeId::kDate64)
    .value("LARGE_UTF8", TypeId::kLargeUtf8)
    .value("LARGE_BINARY", TypeId::kLargeBinary)
    .value("Binary", TypeId::Binary)
    .value("Utf8", TypeId::Utf8)
    .value("Int64", TypeId::Int64)
    .value("Boolean", TypeId::Boolean)
    .value("Date32", TypeId::Date32)
    .value("Decimal128", TypeId::Decimal128);
  nb::class_<Type>(module, "Type", "Read-only type descriptor. Compare by value; descriptors are unhashable.\nUse fixed-width integers, float32, float64, utf8, boolean, date32 or decimal128(precision, scale). Use binary() for bytes and timestamp('us', tz=None) for microseconds.")
    .def_static("date64", &Type::Date64)
    .def_static("large_utf8", &Type::LargeUtf8)
    .def_static("large_binary", &Type::LargeBinary)
    .def_static("binary", &Type::Binary)
    .def_static("timestamp", [](const std::string& unit, nb::object tz) {
      if (unit != "us") throw nb::value_error("timestamp requires microseconds (us)");
      if (tz.is_none()) return Type::TimestampUs();
      auto zone = nb::cast<std::string>(tz);
      if (zone.empty()) return Type::TimestampUs();
      if (zone != "UTC") throw nb::value_error("timestamp timezone must be UTC or naive");
      return Type::TimestampUtc();
    }, "unit"_a, "tz"_a = nb::none())
    .def_prop_ro_static("int8", [](nb::handle) { return Type::Int8; })
    .def_prop_ro_static("int16", [](nb::handle) { return Type::Int16; })
    .def_prop_ro_static("uint8", [](nb::handle) { return Type::UInt8; })
    .def_prop_ro_static("uint16", [](nb::handle) { return Type::UInt16; })
    .def_prop_ro_static("uint32", [](nb::handle) { return Type::UInt32; })
    .def_prop_ro_static("uint64", [](nb::handle) { return Type::UInt64; })
    .def_prop_ro_static("int32", [](nb::handle) { return Type::Int32; })
    .def_prop_ro_static("float32", [](nb::handle) { return Type::Float32; })
    .def_prop_ro_static("float64", [](nb::handle) { return Type::Float64; })
    .def_prop_ro_static("utf8", [](nb::handle) { return Type::Utf8; })
    .def_prop_ro_static("int64", [](nb::handle) { return Type::Int64; })
    .def_prop_ro_static("boolean", [](nb::handle) { return Type::Boolean; })
    .def_prop_ro_static("date32", [](nb::handle) { return Type::Date32; })
    .def_prop_ro("id", &Type::id)
    .def_prop_ro("precision", &Type::precision)
    .def_prop_ro("scale", &Type::scale)
    .def_static("decimal128", [](nb::typed<nb::handle, int> precision, nb::typed<nb::handle, int> scale) {
      return Type::Decimal128(DecimalParameter(precision), DecimalParameter(scale));
    }, "precision"_a, "scale"_a,
                "Exact decimal type with precision 1..38 and scale 0..precision.")
    .def("__eq__", [](Type self, Type other) { return self == other; }, nb::is_operator())
    .def("__repr__", TypeName);
  nb::class_<Field>(module, "Field", "Read-only column name, type, nullability and ordered binary metadata pairs.")
    .def_ro("name", &Field::name)
    .def_prop_ro("type", [](const Field& self) { return self.type; })
    .def_ro("nullable", &Field::nullable)
    .def_prop_ro("metadata", [](const Field& self) { return MetadataTuple(self.metadata); })
    .def("__eq__", [](const Field& self, const Field& other) { return self == other; }, nb::is_operator())
    .def("__repr__", FieldName);
  nb::class_<Schema>(module, "Schema", "Read-only schema snapshot with fields and ordered (bytes, bytes) metadata.\nSnapshots compare by value, are unhashable and do not retain data buffers.")
    .def_prop_ro("fields", [](const Schema& self) {
      auto fields = nb::steal<nb::tuple>(PyTuple_New(self.fields.size()));
      if (!fields.is_valid()) throw nb::python_error();
      for (std::size_t i = 0; i < self.fields.size(); ++i)
        PyTuple_SET_ITEM(fields.ptr(), i, nb::cast(self.fields[i], nb::rv_policy::copy).release().ptr());
      return fields;
    })
    .def_prop_ro("metadata", [](const Schema& self) { return MetadataTuple(self.metadata); })
    .def("__eq__", [](const Schema& self, const Schema& other) { return self == other; }, nb::is_operator())
    .def("__repr__", [](const Schema& self) {
      std::string result = "Schema([";
      for (std::size_t i = 0; i < self.fields.size(); ++i) {
        if (i) result += ", ";
        result += FieldName(self.fields[i]);
      }
      return result + "])";
    });
  // Value equality must not coexist with object identity hashes.
  for (const char* name : {"Type", "Field", "Schema"})
    module.attr(name).attr("__hash__") = nb::none();
}
}  // namespace quixote::python
