// SPDX-License-Identifier: MIT
// Vortex 0.93 exports scans as Arrow streams. Strings arrive as views and
// low-cardinality columns can arrive as dictionaries; interop normalizes both
// before import, as for any other foreign Arrow input.
#include "vortex/source.h"

#include "interchange/internal.h"

namespace quixote::detail::vortex {
namespace {
std::string Quoted(const std::string& path) { return "'" + path + "'"; }

Schema SchemaFromDtype(const SessionHandle& session, const vx_dtype* dtype, const std::string& path) {
  if (vx_dtype_get_variant(dtype) != DTYPE_STRUCT)
    throw EngineError(ErrorCode::Type, "Vortex file " + Quoted(path) + " does not hold a struct of columns");
  interop::Owned<ArrowSchema> arrow;
  ErrorSlot error;
  if (vx_dtype_to_arrow_schema(session.get(), dtype, &arrow.value, error.out()) != 0)
    error.Check("read schema of Vortex file " + Quoted(path), ErrorCode::Type);
  auto read = [](ArrowSchema* schema) {
    if (!interop::NeedsNormalize(schema)) return interop::ReadSchema(schema);
    interop::Owned<ArrowSchema> normalized;
    interop::NormalizeSchema(schema, &normalized.value);
    return interop::ReadSchema(&normalized.value);
  };
  try {
    return read(&arrow.value);
  } catch (const EngineError& e) {
    // Name the first column the engine cannot represent. The probe borrows
    // each child; it owns nothing, so it has no release callback.
    for (int64_t i = 0; i < arrow.value.n_children; ++i) {
      ArrowSchema* child = arrow.value.children[i];
      ArrowSchema probe{};
      probe.format = "+s";
      probe.n_children = 1;
      probe.children = &child;
      try {
        (void)read(&probe);
      } catch (const EngineError& column) {
        throw EngineError(column.code(), "Vortex file " + Quoted(path) + " column " +
                                             (child->name ? child->name : "?") + ": " + column.what());
      }
    }
    throw EngineError(e.code(), "Vortex file " + Quoted(path) + ": " + e.what());
  }
}
}  // namespace

FileSource::FileSource(DataSourceHandle source, std::string path, Schema schema, uint64_t rows)
    : source_(std::move(source)), path_(std::move(path)), schema_(std::move(schema)), rows_(rows) {}

FileSource FileSource::Open(const SessionHandle& session, const std::string& path) {
  const vx_view view = View(path);
  const vx_data_source_options options{&view, 1};
  ErrorSlot error;
  DataSourceHandle source(vx_data_source_new(session.get(), &options, error.out()));
  error.Check("open Vortex file " + Quoted(path), ErrorCode::IO);
  if (!source) throw EngineError(ErrorCode::IO, "open Vortex file " + Quoted(path) + ": no data source");
  DtypeHandle dtype(vx_data_source_dtype(source.get()));
  if (!dtype) throw EngineError(ErrorCode::IO, "Vortex file " + Quoted(path) + " has no schema");
  auto schema = SchemaFromDtype(session, dtype.get(), path);
  vx_estimate rows{};
  vx_data_source_get_row_count(source.get(), &rows);
  if (rows.type != VX_ESTIMATE_EXACT)
    throw EngineError(ErrorCode::Invalid, "Vortex file has no exact row count: " + path);
  return FileSource(std::move(source), path, std::move(schema), rows.estimate);
}

RangeReader::RangeReader(const SessionHandle& session, const FileSource& source,
                         std::span<const std::string> columns, uint64_t begin, uint64_t end)
    : path_(source.path()) {
  if (begin > end || end > source.rows())
    throw EngineError(ErrorCode::Internal, "invalid Vortex row range for " + Quoted(path_));
  std::vector<vx_view> names;
  names.reserve(columns.size());
  for (const auto& column : columns) names.push_back(View(column));
  ExpressionHandle root(vx_expression_root());
  ExpressionHandle projection(vx_expression_select(names.data(), names.size(), root.get()));
  vx_scan_options options{};
  options.projection = projection.get();
  options.row_range_begin = begin;
  options.row_range_end = end;
  options.ordered = true;
  ErrorSlot error;
  // Row range [0, 0) means "no limit" to Vortex; an empty range reads nothing.
  if (begin == end) return;
  ScanHandle scan(vx_data_source_scan(source.get(), &options, nullptr, error.out()));
  error.Check("scan Vortex file " + Quoted(path_), ErrorCode::IO);
  PartitionHandle partition(vx_scan_next_partition(scan.get(), error.out()));
  error.Check("scan Vortex file " + Quoted(path_), ErrorCode::IO);
  if (!partition) return;
  PartitionHandle extra(vx_scan_next_partition(scan.get(), error.out()));
  error.Check("scan Vortex file " + Quoted(path_), ErrorCode::IO);
  if (extra) throw EngineError(ErrorCode::Internal, "Vortex returned several partitions for " + Quoted(path_));
  // Consumes the partition, including on failure.
  if (vx_partition_scan_arrow(session.get(), partition.release(), &stream_, error.out()) != 0)
    error.Check("read Vortex file " + Quoted(path_), ErrorCode::IO);
  if (const int code = stream_.get_schema(&stream_, &schema_); code != 0) {
    const char* message = stream_.get_last_error ? stream_.get_last_error(&stream_) : nullptr;
    throw EngineError(ErrorCode::IO, "read Vortex file " + Quoted(path_) + ": " +
                                         (message ? message : "Arrow stream has no schema"));
  }
}

RangeReader::RangeReader(RangeReader&& other) noexcept
    : path_(std::move(other.path_)), stream_(std::exchange(other.stream_, {})),
      schema_(std::exchange(other.schema_, {})) {}

RangeReader& RangeReader::operator=(RangeReader&& other) noexcept {
  if (this != &other) {
    interop::Release(&schema_);
    interop::Release(&stream_);
    path_ = std::move(other.path_);
    stream_ = std::exchange(other.stream_, {});
    schema_ = std::exchange(other.schema_, {});
  }
  return *this;
}

RangeReader::~RangeReader() {
  interop::Release(&schema_);
  interop::Release(&stream_);
}

std::optional<Batch> RangeReader::Next() {
  while (stream_.release) {
    interop::Owned<ArrowArray> array;
    if (const int code = stream_.get_next(&stream_, &array.value); code != 0) {
      const char* message = stream_.get_last_error ? stream_.get_last_error(&stream_) : nullptr;
      std::string text = "read Vortex file " + Quoted(path_) + ": " + (message ? message : "Arrow stream failed");
      interop::Release(&schema_);
      interop::Release(&stream_);
      throw EngineError(ErrorCode::IO, std::move(text));
    }
    if (!array.value.release) {
      interop::Release(&schema_);
      interop::Release(&stream_);
      return std::nullopt;
    }
    if (array.value.length == 0) continue;
    return interop::ReadArray(&schema_, &array.value);
  }
  return std::nullopt;
}
}  // namespace quixote::detail::vortex
