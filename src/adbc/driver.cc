// SPDX-License-Identifier: Apache-2.0
// ADBC 1.1 driver over Session::Sql/Execute. Every entry point is noexcept at
// the C boundary and converts exceptions to ADBC status codes.
#include "adbc/internal.h"

#include <cerrno>
#include <cstring>
#include <limits>
#include <new>

#include "batch.h"
#include "decimal.h"
#include "interchange/internal.h"
#include "nanoarrow/nanoarrow.h"
#include "query.h"
#include "quixote/adbc.h"
#include "quixote/interchange.h"
#include "quixote/sql.h"
#include "sql/ast.h"
#include "sql/catalog.h"
#include "utf8.h"

#ifdef QUIXOTE_ADBC_PARQUET
#include "quixote/parquet.h"
#endif

namespace quixote::adbc {

// --------------------------------------------------------------------------
// Errors
// --------------------------------------------------------------------------

void Fail(AdbcStatusCode code, std::string message) { throw DriverError{code, std::move(message)}; }

AdbcStatusCode StatusFromEngine(ErrorCode code) noexcept {
  switch (code) {
    case ErrorCode::Invalid: case ErrorCode::Type: return ADBC_STATUS_INVALID_ARGUMENT;
    case ErrorCode::ResourceLimit: return ADBC_STATUS_INTERNAL;
    case ErrorCode::Cancelled: return ADBC_STATUS_CANCELLED;
    case ErrorCode::NotImplemented: return ADBC_STATUS_NOT_IMPLEMENTED;
    case ErrorCode::IO: return ADBC_STATUS_IO;
    case ErrorCode::Internal: return ADBC_STATUS_INTERNAL;
  }
  return ADBC_STATUS_INTERNAL;
}

namespace {

constexpr char kOutOfMemory[] = "out of memory while reporting an ADBC error";

void ReleaseAllocatedError(AdbcError* error) {
  delete[] error->message;
  error->message = nullptr;
  error->release = nullptr;
}
void ReleaseStaticError(AdbcError* error) {
  error->message = nullptr;
  error->release = nullptr;
}

const char* SqlState(AdbcStatusCode code) {
  switch (code) {
    case ADBC_STATUS_NOT_IMPLEMENTED: return "0A000";
    case ADBC_STATUS_CANCELLED: return "57014";
    case ADBC_STATUS_INVALID_ARGUMENT: return "42000";
    case ADBC_STATUS_NOT_FOUND: return "42S02";
    case ADBC_STATUS_ALREADY_EXISTS: return "42S01";
    default: return "HY000";
  }
}

}  // namespace

void SetError(AdbcError* error, AdbcStatusCode code, std::string_view message) noexcept {
  if (!error) return;
  if (error->release) error->release(error);
  // Only 1.1 callers (vendor_code == PRIVATE_DATA from ADBC_ERROR_INIT) have
  // private_data/private_driver fields; 1.0-sized errors must not be touched there.
  if (error->vendor_code == ADBC_ERROR_VENDOR_CODE_PRIVATE_DATA) {
    error->private_data = nullptr;
  } else {
    error->vendor_code = 0;
  }
  std::memcpy(error->sqlstate, SqlState(code), 5);
  auto* text = new (std::nothrow) char[message.size() + 1];
  if (text) {
    std::memcpy(text, message.data(), message.size());
    text[message.size()] = '\0';
    error->message = text;
    error->release = ReleaseAllocatedError;
  } else {
    error->message = const_cast<char*>(kOutOfMemory);
    error->release = ReleaseStaticError;
  }
}

AdbcStatusCode Guard(AdbcError* error, const std::function<void()>& fn) noexcept {
  try {
    fn();
    return ADBC_STATUS_OK;
  } catch (const DriverError& e) {
    SetError(error, e.code, e.message);
    return e.code;
  } catch (const EngineError& e) {
    const auto code = StatusFromEngine(e.code());
    SetError(error, code, e.what());
    return code;
  } catch (const std::bad_alloc&) {
    SetError(error, ADBC_STATUS_INTERNAL, "out of memory");
    return ADBC_STATUS_INTERNAL;
  } catch (const std::exception& e) {
    SetError(error, ADBC_STATUS_INTERNAL, e.what());
    return ADBC_STATUS_INTERNAL;
  } catch (...) {
    SetError(error, ADBC_STATUS_INTERNAL, "unknown native exception");
    return ADBC_STATUS_INTERNAL;
  }
}

void ExportSingleBatch(ArrowSchema* schema, ArrowArray* array, ArrowArrayStream* out) {
  if (ArrowBasicArrayStreamInit(out, schema, 1) != NANOARROW_OK) Fail(ADBC_STATUS_INTERNAL, "out of memory");
  ArrowBasicArrayStreamSetArray(out, 0, array);
}

namespace {

// --------------------------------------------------------------------------
// Objects
// --------------------------------------------------------------------------

std::optional<uint64_t> ParseCount(std::string_view key, std::string_view value) {
  uint64_t out = 0;
  if (value.empty()) Fail(ADBC_STATUS_INVALID_ARGUMENT, std::string(key) + " must be a positive integer");
  for (char c : value) {
    if (c < '0' || c > '9') Fail(ADBC_STATUS_INVALID_ARGUMENT, std::string(key) + " must be a positive integer");
    if (out > (std::numeric_limits<uint64_t>::max() - (c - '0')) / 10)
      Fail(ADBC_STATUS_INVALID_ARGUMENT, std::string(key) + " is too large");
    out = out * 10 + static_cast<uint64_t>(c - '0');
  }
  if (out == 0) Fail(ADBC_STATUS_INVALID_ARGUMENT, std::string(key) + " must be positive");
  return out;
}

constexpr std::string_view kCpuThreads = "quixote.cpu_threads";
constexpr std::string_view kIoThreads = "quixote.io_threads";
constexpr std::string_view kMemoryLimit = "quixote.memory_limit";
constexpr std::string_view kQueryMemoryLimit = "quixote.query_memory_limit";

struct DatabaseState {
  std::mutex mutex;
  RuntimeOptions runtime_options{1, 1, 1ull << 30};
  uint64_t query_memory_limit = 512ull << 20;
  std::shared_ptr<Runtime> runtime;
  std::shared_ptr<detail::DatabaseCatalog> catalog;
  std::atomic<int64_t> connections{0};
};

struct ConnectionState {
  DatabaseState* database = nullptr;
  std::unique_ptr<Session> session;
  std::atomic<int64_t> statements{0};
  std::mutex mutex;  // serializes statement work and metadata on this connection
};

// One query execution exported as a stream. Shared by the statement (to cancel
// or invalidate it) and the stream (to pull batches).
struct Execution {
  std::mutex mutex;  // serializes the consumer's stream callbacks
  std::optional<ResultStream> stream;
  std::function<void()> cancel;
  std::atomic<bool> invalidated{false};
  Schema schema;
  AdbcStatusCode last_status = ADBC_STATUS_OK;
  AdbcError last_error = ADBC_ERROR_INIT;
  ~Execution() { if (last_error.release) last_error.release(&last_error); }
  void Invalidate() noexcept {
    invalidated = true;
    if (cancel) cancel();
  }
};

enum class IngestMode { Create, Append, Replace, CreateAppend };

struct StatementState {
  ConnectionState* connection = nullptr;
  std::optional<std::string> sql;
  std::optional<std::vector<sql::StatementAst>> prepared;
  std::optional<Table> bound;
  std::optional<std::string> target_table, target_catalog, target_schema;
  bool temporary = false;
  IngestMode mode = IngestMode::Create;
  // Written by execute calls and read by StatementCancel from another thread.
  std::atomic<std::shared_ptr<Execution>> active;
  std::atomic<bool> running{false};

  void InvalidateActive() noexcept {
    if (auto previous = active.exchange(nullptr)) previous->Invalidate();
  }
};

template <class T>
T* Get(void* private_data, const char* what) {
  if (!private_data) Fail(ADBC_STATUS_INVALID_STATE, std::string(what) + " is not initialized");
  return static_cast<T*>(private_data);
}

// --------------------------------------------------------------------------
// Result stream
// --------------------------------------------------------------------------

struct StreamPrivate {
  std::shared_ptr<Execution> execution;
};

int StreamCode(AdbcStatusCode code) {
  switch (code) {
    case ADBC_STATUS_INVALID_ARGUMENT: return EINVAL;
    case ADBC_STATUS_CANCELLED: return ECANCELED;
    case ADBC_STATUS_NOT_IMPLEMENTED: return ENOSYS;
    case ADBC_STATUS_INTERNAL: return ENOMEM;
    default: return EIO;
  }
}

int Record(Execution& e, AdbcStatusCode code, std::string_view message) {
  e.last_status = code;
  SetError(&e.last_error, code, message);
  return StreamCode(code);
}

template <class F>
int StreamCall(Execution& e, F&& fn) noexcept {
  try {
    return fn();
  } catch (const DriverError& err) {
    return Record(e, err.code, err.message);
  } catch (const EngineError& err) {
    return Record(e, StatusFromEngine(err.code()), err.what());
  } catch (const std::bad_alloc&) {
    return Record(e, ADBC_STATUS_INTERNAL, "out of memory");
  } catch (const std::exception& err) {
    return Record(e, ADBC_STATUS_INTERNAL, err.what());
  } catch (...) {
    return Record(e, ADBC_STATUS_INTERNAL, "unknown native exception");
  }
}

int StreamGetSchema(ArrowArrayStream* stream, ArrowSchema* out);
int StreamGetNext(ArrowArrayStream* stream, ArrowArray* out);
const char* StreamGetLastError(ArrowArrayStream* stream);
void StreamRelease(ArrowArrayStream* stream);

Execution& StreamExecution(ArrowArrayStream* stream) {
  return *static_cast<StreamPrivate*>(stream->private_data)->execution;
}

int StreamGetSchema(ArrowArrayStream* stream, ArrowSchema* out) {
  if (!stream || !stream->release || !stream->private_data || !out) return EINVAL;
  auto& e = StreamExecution(stream);
  std::lock_guard lock(e.mutex);
  return StreamCall(e, [&] {
    detail::interop::WriteSchema(e.schema, out);
    return 0;
  });
}

int StreamGetNext(ArrowArrayStream* stream, ArrowArray* out) {
  if (!stream || !stream->release || !stream->private_data || !out) return EINVAL;
  auto& e = StreamExecution(stream);
  std::lock_guard lock(e.mutex);
  return StreamCall(e, [&] {
    if (e.invalidated) Fail(ADBC_STATUS_CANCELLED, "statement was re-executed, cancelled or released");
    std::optional<Batch> batch;
    if (e.stream) batch = e.stream->Next();
    if (e.invalidated) Fail(ADBC_STATUS_CANCELLED, "statement was re-executed, cancelled or released");
    if (!batch) {
      e.stream.reset();
      out->release = nullptr;
      return 0;
    }
    detail::interop::WriteArray(*batch, out);
    return 0;
  });
}

const char* StreamGetLastError(ArrowArrayStream* stream) {
  if (!stream || !stream->release || !stream->private_data) return nullptr;
  auto& e = StreamExecution(stream);
  return e.last_error.message;
}

void StreamRelease(ArrowArrayStream* stream) {
  if (!stream || !stream->release) return;
  auto* state = static_cast<StreamPrivate*>(stream->private_data);
  if (state) {
    {
      // Wait for any in-flight callback, then drop this execution's stream only.
      std::lock_guard lock(state->execution->mutex);
      try { state->execution->stream.reset(); } catch (...) {}
    }
    delete state;
  }
  stream->private_data = nullptr;
  stream->release = nullptr;
}

void ExportExecution(std::shared_ptr<Execution> execution, ArrowArrayStream* out) {
  auto state = std::make_unique<StreamPrivate>();
  state->execution = std::move(execution);
  out->get_schema = StreamGetSchema;
  out->get_next = StreamGetNext;
  out->get_last_error = StreamGetLastError;
  out->release = StreamRelease;
  out->private_data = state.release();
}

std::shared_ptr<Execution> StartStream(const Query& query) {
  auto execution = std::make_shared<Execution>();
  execution->schema = query.schema();
  auto stream = query.Stream();
  execution->cancel = detail::QueryAccess::CancelHandle(stream);
  execution->stream.emplace(std::move(stream));
  return execution;
}

// --------------------------------------------------------------------------
// Parameters
// --------------------------------------------------------------------------

Table Materialize(std::shared_ptr<BatchSource> source, const Session& session) {
  return session.FromSource(std::move(source)).Collect();
}

sql::BoundParam ParamAt(const Batch& batch, size_t column, uint64_t row) {
  const auto& type = batch.schema().fields[column].type;
  const auto& data = detail::Columns(batch)[column];
  sql::BoundParam p;
  p.type = type;
  const auto index = data.offset + row;
  const bool valid = !data.validity.size() ||
      (std::to_integer<unsigned>(data.validity.data()[index / 8]) & (1u << (index % 8))) != 0;
  p.is_null = !valid;
  if (!valid) return p;
  auto load = [&](auto tag) {
    using T = decltype(tag);
    T value;
    std::memcpy(&value, data.values.data() + index * sizeof(T), sizeof(T));
    return value;
  };
  switch (type.id()) {
    case TypeId::Boolean:
      p.bool_val = ((std::to_integer<unsigned>(data.values.data()[index / 8]) >> (index % 8)) & 1) != 0;
      break;
    case TypeId::Int8: p.int_val = load(int8_t{}); break;
    case TypeId::Int16: p.int_val = load(int16_t{}); break;
    case TypeId::Int32: case TypeId::Date32: p.int_val = load(int32_t{}); break;
    case TypeId::Int64: case TypeId::kDate64: case TypeId::Timestamp: p.int_val = load(int64_t{}); break;
    case TypeId::UInt8: p.uint_val = load(uint8_t{}); break;
    case TypeId::UInt16: p.uint_val = load(uint16_t{}); break;
    case TypeId::UInt32: p.uint_val = load(uint32_t{}); break;
    case TypeId::UInt64: p.uint_val = load(uint64_t{}); break;
    case TypeId::Float32: p.float32_val = load(float{}); break;
    case TypeId::Float64: p.float_val = load(double{}); break;
    case TypeId::Utf8: case TypeId::kLargeUtf8: case TypeId::Binary: case TypeId::kLargeBinary: {
      auto value = detail::StringAt(data, row);
      p.text_val = value ? std::string(*value) : std::string();
      break;
    }
    case TypeId::Decimal128:
      p.decimal_str = detail::DecimalString(load(detail::Int128{}), type.scale());
      break;
    default:
      Fail(ADBC_STATUS_NOT_IMPLEMENTED, "unsupported parameter type: " + type.ToString());
  }
  return p;
}

std::vector<std::vector<sql::BoundParam>> ParamRows(const std::optional<Table>& bound) {
  std::vector<std::vector<sql::BoundParam>> rows;
  if (!bound) return rows;
  for (const auto& batch : bound->batches()) {
    for (uint64_t r = 0; r < batch.num_rows(); ++r) {
      std::vector<sql::BoundParam> row;
      for (size_t c = 0; c < batch.schema().fields.size(); ++c) row.push_back(ParamAt(batch, c, r));
      rows.push_back(std::move(row));
    }
  }
  return rows;
}

bool ProducesRows(const sql::StatementAst& stmt) {
  return std::holds_alternative<sql::QueryAst>(stmt.body) ||
         std::holds_alternative<sql::ShowTablesAst>(stmt.body) ||
         std::holds_alternative<sql::DescribeAst>(stmt.body) ||
         (std::holds_alternative<sql::ExplainAst>(stmt.body) && !std::get<sql::ExplainAst>(stmt.body).analyze);
}

// --------------------------------------------------------------------------
// Ingest
// --------------------------------------------------------------------------

int64_t Ingest(StatementState& st) {
  if (!st.bound) Fail(ADBC_STATUS_INVALID_STATE, "bulk ingest requires bound data");
  if (st.temporary && (st.target_catalog || st.target_schema))
    Fail(ADBC_STATUS_INVALID_ARGUMENT, "temporary ingest cannot name a catalog or schema");
  auto catalog = detail::CatalogAccess::Get(*st.connection->session);
  catalog->CheckOpen();
  auto target = st.temporary ? catalog->temp : catalog->database;
  if (st.target_catalog && detail::FoldAscii(*st.target_catalog) != detail::FoldAscii(target->default_catalog()))
    Fail(ADBC_STATUS_NOT_FOUND, "unknown catalog: " + *st.target_catalog);
  const std::string schema = st.temporary ? "temp" : st.target_schema.value_or(target->default_schema());
  using Mode = detail::DatabaseCatalog::IngestMode;
  const Mode mode = st.mode == IngestMode::Append ? Mode::Append
                  : st.mode == IngestMode::Replace ? Mode::Replace
                  : st.mode == IngestMode::CreateAppend ? Mode::CreateAppend : Mode::Create;
  const auto rows = static_cast<int64_t>(st.bound->num_rows());
  switch (target->IngestTable(schema, *st.target_table, *st.bound, mode)) {
    case detail::DatabaseCatalog::IngestStatus::Ok: break;
    case detail::DatabaseCatalog::IngestStatus::NotFound:
      Fail(ADBC_STATUS_NOT_FOUND, "ingest target does not exist: " + *st.target_table);
    case detail::DatabaseCatalog::IngestStatus::AlreadyExists:
      Fail(ADBC_STATUS_ALREADY_EXISTS, "ingest target already exists: " + *st.target_table);
    case detail::DatabaseCatalog::IngestStatus::SchemaMismatch:
      Fail(ADBC_STATUS_ALREADY_EXISTS, "ingest data does not match the schema of " + *st.target_table);
  }
  st.bound.reset();
  return rows;
}

// --------------------------------------------------------------------------
// Execution
// --------------------------------------------------------------------------

const std::vector<sql::StatementAst>& Parsed(StatementState& st) {
  if (!st.prepared) {
    if (!st.sql) Fail(ADBC_STATUS_INVALID_STATE, "statement has no SQL query");
    auto statements = sql::ParseScript(*st.sql);
    if (statements.empty()) Fail(ADBC_STATUS_INVALID_ARGUMENT, "empty SQL query");
    st.prepared = std::move(statements);
  }
  return *st.prepared;
}

// Marks a synchronous execution so StatementCancel can interrupt it.
struct Running {
  explicit Running(StatementState& st) : st(st) { st.running = true; }
  ~Running() { st.running = false; }
  StatementState& st;
};

void ExecuteQuery(StatementState& st, ArrowArrayStream* out, int64_t* rows_affected) {
  st.InvalidateActive();
  if (rows_affected) *rows_affected = -1;
  if (st.target_table) {
    if (out) Fail(ADBC_STATUS_INVALID_ARGUMENT, "bulk ingest does not return a result set");
    Running running(st);
    const auto rows = Ingest(st);
    if (rows_affected) *rows_affected = rows;
    return;
  }
  auto& session = *st.connection->session;
  const auto& statements = Parsed(st);
  auto param_rows = ParamRows(st.bound);
  size_t expected = 0;
  for (const auto& stmt : statements) expected = std::max(expected, stmt.param_count);
  if (expected == 0 && !param_rows.empty() && param_rows.front().empty()) param_rows.clear();
  if (expected > 0 && param_rows.empty())
    Fail(ADBC_STATUS_INVALID_STATE, "statement has " + std::to_string(expected) + " parameters but none are bound");
  for (const auto& row : param_rows) {
    if (row.size() < expected)
      Fail(ADBC_STATUS_INVALID_ARGUMENT, "bound parameters have fewer columns than the statement needs");
  }
  if (out && param_rows.size() > 1)
    Fail(ADBC_STATUS_NOT_IMPLEMENTED, "a result set can be returned for at most one row of bound parameters");
  if (param_rows.empty()) param_rows.emplace_back();

  Running running(st);
  int64_t affected = 0;
  bool any_count = false;
  const std::map<std::string, Query> no_tables;
  for (const auto& params : param_rows) {
    for (size_t i = 0; i < statements.size(); ++i) {
      const auto& stmt = statements[i];
      const bool last = i + 1 == statements.size();
      if (last && out && ProducesRows(stmt)) {
        auto query = sql::PlanStatement(session, stmt, no_tables, params);
        st.active.store(StartStream(query));
        continue;
      }
      auto result = sql::ExecuteStatement(session, stmt, no_tables, {}, params);
      if (result.rows_affected >= 0) {
        affected += result.rows_affected;
        any_count = true;
      }
      if (last && out) {
        // As DuckDB does, a statement without result rows returns a Count column: one
        // row with the affected row count when known (CREATE TABLE AS), else none.
        Query output = result.table ? session.FromTable(std::move(*result.table))
                       : result.rows_affected >= 0
                           ? session.Sql("SELECT CAST(" + std::to_string(result.rows_affected) + " AS BIGINT) AS \"Count\"")
                           : session.Sql("SELECT CAST(0 AS BIGINT) AS \"Count\" WHERE FALSE");
        st.active.store(StartStream(output));
      }
    }
  }
  if (out) ExportExecution(st.active.load(), out);
  if (rows_affected && any_count) *rows_affected = affected;
}

Schema ExecuteSchema(StatementState& st) {
  const auto& statements = Parsed(st);
  const auto& stmt = statements.back();
  if (!ProducesRows(stmt)) return Schema{};
  auto params = ParamRows(st.bound);
  std::vector<sql::BoundParam> row;
  if (!params.empty()) row = params.front();
  if (row.size() < stmt.param_count) {
    // Plan with typed NULLs of the inferred types so the result schema is known.
    auto types = sql::InferParameterTypes(*st.connection->session, stmt);
    row.resize(stmt.param_count);
    for (size_t i = 0; i < types.size(); ++i) {
      if (row[i].is_null) row[i].type = types[i].value_or(Type::Int32);
    }
  }
  return sql::PlanStatement(*st.connection->session, stmt, {}, row).schema();
}

std::optional<std::string> OptionalString(const char* value) {
  if (!value) return std::nullopt;
  return std::string(value);
}

std::string_view Required(const char* value, const char* what) {
  if (!value) Fail(ADBC_STATUS_INVALID_ARGUMENT, std::string(what) + " must not be null");
  return value;
}

}  // namespace
}  // namespace quixote::adbc

// ----------------------------------------------------------------------------
// C entry points (hidden; exposed only through the AdbcDriver function table)
// ----------------------------------------------------------------------------

namespace {
using namespace quixote;
using namespace quixote::adbc;

AdbcStatusCode QxDatabaseNew(AdbcDatabase* database, AdbcError* error) {
  return Guard(error, [&] {
    if (!database) Fail(ADBC_STATUS_INVALID_ARGUMENT, "database is null");
    if (database->private_data) Fail(ADBC_STATUS_INVALID_STATE, "database is already initialized");
    database->private_data = new DatabaseState();
  });
}

AdbcStatusCode QxDatabaseSetOption(AdbcDatabase* database, const char* key, const char* value, AdbcError* error) {
  return Guard(error, [&] {
    auto* db = Get<DatabaseState>(database ? database->private_data : nullptr, "database");
    const auto k = Required(key, "option key");
    std::lock_guard lock(db->mutex);
    if (db->runtime) Fail(ADBC_STATUS_INVALID_STATE, "database options must be set before AdbcDatabaseInit");
    const std::string_view v = value ? value : "";
    if (k == "uri") {
      // Driver managers pass the whole URI when they pick the driver from its scheme
      // (quixote://), so accept the scheme forms of an in-memory database.
      std::string_view rest = v;
      if (rest.substr(0, 8) == "quixote:") rest.remove_prefix(8);
      if (rest.substr(0, 2) == "//") rest.remove_prefix(2);
      if (!rest.empty() && rest != ":memory:")
        Fail(ADBC_STATUS_INVALID_ARGUMENT,
             "Quixote databases are in memory; use quixote://, quixote://:memory: or :memory:, got: " +
                 std::string(v));
    } else if (k == kCpuThreads) {
      db->runtime_options.cpu_threads = *ParseCount(k, v);
    } else if (k == kIoThreads) {
      db->runtime_options.io_threads = *ParseCount(k, v);
    } else if (k == kMemoryLimit) {
      db->runtime_options.memory_limit = *ParseCount(k, v);
    } else if (k == kQueryMemoryLimit) {
      db->query_memory_limit = *ParseCount(k, v);
    } else {
      Fail(ADBC_STATUS_NOT_IMPLEMENTED, "unknown database option: " + std::string(k));
    }
  });
}

AdbcStatusCode QxDatabaseInit(AdbcDatabase* database, AdbcError* error) {
  return Guard(error, [&] {
    auto* db = Get<DatabaseState>(database ? database->private_data : nullptr, "database");
    std::lock_guard lock(db->mutex);
    if (db->runtime) Fail(ADBC_STATUS_INVALID_STATE, "database is already initialized");
    db->runtime = Runtime::Make(db->runtime_options);
    db->catalog = std::make_shared<detail::DatabaseCatalog>();
  });
}

AdbcStatusCode QxDatabaseRelease(AdbcDatabase* database, AdbcError* error) {
  return Guard(error, [&] {
    auto* db = Get<DatabaseState>(database ? database->private_data : nullptr, "database");
    if (db->connections.load() > 0) Fail(ADBC_STATUS_INVALID_STATE, "database still has open connections");
    if (db->runtime) db->runtime->Close();
    delete db;
    database->private_data = nullptr;
  });
}

AdbcStatusCode QxConnectionNew(AdbcConnection* connection, AdbcError* error) {
  return Guard(error, [&] {
    if (!connection) Fail(ADBC_STATUS_INVALID_ARGUMENT, "connection is null");
    if (connection->private_data) Fail(ADBC_STATUS_INVALID_STATE, "connection is already initialized");
    connection->private_data = new ConnectionState();
  });
}

AdbcStatusCode QxConnectionSetOption(AdbcConnection* connection, const char* key, const char* value,
                                     AdbcError* error) {
  return Guard(error, [&] {
    (void)Get<ConnectionState>(connection ? connection->private_data : nullptr, "connection");
    const auto k = Required(key, "option key");
    const std::string_view v = value ? value : "";
    if (k == ADBC_CONNECTION_OPTION_AUTOCOMMIT) {
      if (v == ADBC_OPTION_VALUE_ENABLED) return;
      if (v == ADBC_OPTION_VALUE_DISABLED)
        Fail(ADBC_STATUS_NOT_IMPLEMENTED, "Quixote supports autocommit only");
      Fail(ADBC_STATUS_INVALID_ARGUMENT, "invalid autocommit value: " + std::string(v));
    }
    if (k == ADBC_CONNECTION_OPTION_READ_ONLY && v == ADBC_OPTION_VALUE_DISABLED) return;
    Fail(ADBC_STATUS_NOT_IMPLEMENTED, "unknown connection option: " + std::string(k));
  });
}

AdbcStatusCode QxConnectionInit(AdbcConnection* connection, AdbcDatabase* database, AdbcError* error) {
  return Guard(error, [&] {
    auto* conn = Get<ConnectionState>(connection ? connection->private_data : nullptr, "connection");
    auto* db = Get<DatabaseState>(database ? database->private_data : nullptr, "database");
    if (conn->session) Fail(ADBC_STATUS_INVALID_STATE, "connection is already initialized");
    std::shared_ptr<Runtime> runtime;
    std::shared_ptr<detail::DatabaseCatalog> catalog;
    uint64_t limit;
    {
      std::lock_guard lock(db->mutex);
      if (!db->runtime) Fail(ADBC_STATUS_INVALID_STATE, "database is not initialized");
      runtime = db->runtime;
      catalog = db->catalog;
      limit = db->query_memory_limit;
    }
    conn->session = detail::CatalogAccess::NewSession(runtime, limit, catalog);
#ifdef QUIXOTE_ADBC_PARQUET
    EnableParquetSql(*conn->session);
#endif
    conn->database = db;
    db->connections.fetch_add(1);
  });
}

ConnectionState* Live(AdbcConnection* connection) {
  auto* conn = Get<ConnectionState>(connection ? connection->private_data : nullptr, "connection");
  if (!conn->session) Fail(ADBC_STATUS_INVALID_STATE, "connection is not initialized");
  return conn;
}

AdbcStatusCode QxConnectionRelease(AdbcConnection* connection, AdbcError* error) {
  return Guard(error, [&] {
    auto* conn = Get<ConnectionState>(connection ? connection->private_data : nullptr, "connection");
    if (conn->statements.load() > 0) Fail(ADBC_STATUS_INVALID_STATE, "connection still has open statements");
    if (conn->session) {
      conn->session->Cancel();
      conn->session->Close();
      conn->session.reset();
      conn->database->connections.fetch_sub(1);
    }
    delete conn;
    connection->private_data = nullptr;
  });
}

AdbcStatusCode QxConnectionCancel(AdbcConnection* connection, AdbcError* error) {
  return Guard(error, [&] { Live(connection)->session->Cancel(); });
}

AdbcStatusCode QxConnectionCommit(AdbcConnection* connection, AdbcError* error) {
  return Guard(error, [&] {
    (void)Live(connection);
    Fail(ADBC_STATUS_INVALID_STATE, "Quixote supports autocommit only");
  });
}

AdbcStatusCode QxConnectionRollback(AdbcConnection* connection, AdbcError* error) {
  return Guard(error, [&] {
    (void)Live(connection);
    Fail(ADBC_STATUS_INVALID_STATE, "Quixote supports autocommit only");
  });
}

AdbcStatusCode QxConnectionGetInfo(AdbcConnection* connection, const uint32_t* info_codes,
                                   size_t info_codes_length, ArrowArrayStream* out, AdbcError* error) {
  return Guard(error, [&] {
    (void)Live(connection);
    if (!out) Fail(ADBC_STATUS_INVALID_ARGUMENT, "output stream is null");
    GetInfo(info_codes, info_codes_length, out);
  });
}

AdbcStatusCode QxConnectionGetObjects(AdbcConnection* connection, int depth, const char* catalog,
                                      const char* db_schema, const char* table_name, const char** table_type,
                                      const char* column_name, ArrowArrayStream* out, AdbcError* error) {
  return Guard(error, [&] {
    auto* conn = Live(connection);
    if (!out) Fail(ADBC_STATUS_INVALID_ARGUMENT, "output stream is null");
    // ADBC_OBJECT_DEPTH_COLUMNS is the same value as ADBC_OBJECT_DEPTH_ALL.
    if (depth != ADBC_OBJECT_DEPTH_ALL && depth != ADBC_OBJECT_DEPTH_CATALOGS &&
        depth != ADBC_OBJECT_DEPTH_DB_SCHEMAS && depth != ADBC_OBJECT_DEPTH_TABLES)
      Fail(ADBC_STATUS_INVALID_ARGUMENT, "invalid GetObjects depth");
    ObjectFilter filter;
    filter.depth = depth;
    filter.catalog = OptionalString(catalog);
    filter.db_schema = OptionalString(db_schema);
    filter.table_name = OptionalString(table_name);
    filter.column_name = OptionalString(column_name);
    if (table_type) {
      filter.table_types.emplace();
      for (auto** t = table_type; *t; ++t) filter.table_types->emplace_back(*t);
    }
    GetObjects(conn->session->ListTables(), filter, out);
  });
}

AdbcStatusCode QxConnectionGetTableSchema(AdbcConnection* connection, const char* catalog, const char* db_schema,
                                          const char* table_name, ArrowSchema* schema, AdbcError* error) {
  return Guard(error, [&] {
    auto* conn = Live(connection);
    const auto name = Required(table_name, "table_name");
    if (!schema) Fail(ADBC_STATUS_INVALID_ARGUMENT, "output schema is null");
    for (const auto& entry : conn->session->ListTables()) {
      if (catalog && detail::FoldAscii(entry.catalog) != detail::FoldAscii(catalog)) continue;
      if (db_schema && detail::FoldAscii(entry.schema) != detail::FoldAscii(db_schema)) continue;
      if (detail::FoldAscii(entry.name) != detail::FoldAscii(name)) continue;
      detail::interop::WriteSchema(entry.table_schema, schema);
      return;
    }
    Fail(ADBC_STATUS_NOT_FOUND, "table not found: " + std::string(name));
  });
}

AdbcStatusCode QxConnectionGetTableTypes(AdbcConnection* connection, ArrowArrayStream* out, AdbcError* error) {
  return Guard(error, [&] {
    (void)Live(connection);
    if (!out) Fail(ADBC_STATUS_INVALID_ARGUMENT, "output stream is null");
    GetTableTypes(out);
  });
}

AdbcStatusCode QxConnectionReadPartition(AdbcConnection*, const uint8_t*, size_t, ArrowArrayStream*,
                                         AdbcError* error) {
  SetError(error, ADBC_STATUS_NOT_IMPLEMENTED, "partitioned results are not supported");
  return ADBC_STATUS_NOT_IMPLEMENTED;
}

AdbcStatusCode QxStatementNew(AdbcConnection* connection, AdbcStatement* statement, AdbcError* error) {
  return Guard(error, [&] {
    auto* conn = Live(connection);
    if (!statement) Fail(ADBC_STATUS_INVALID_ARGUMENT, "statement is null");
    if (statement->private_data) Fail(ADBC_STATUS_INVALID_STATE, "statement is already initialized");
    auto st = std::make_unique<StatementState>();
    st->connection = conn;
    statement->private_data = st.release();
    conn->statements.fetch_add(1);
  });
}

StatementState* LiveStatement(AdbcStatement* statement) {
  return Get<StatementState>(statement ? statement->private_data : nullptr, "statement");
}

AdbcStatusCode QxStatementRelease(AdbcStatement* statement, AdbcError* error) {
  return Guard(error, [&] {
    auto* st = LiveStatement(statement);
    st->InvalidateActive();
    st->connection->statements.fetch_sub(1);
    delete st;
    statement->private_data = nullptr;
  });
}

AdbcStatusCode QxStatementSetSqlQuery(AdbcStatement* statement, const char* query, AdbcError* error) {
  return Guard(error, [&] {
    auto* st = LiveStatement(statement);
    st->sql = std::string(Required(query, "query"));
    st->prepared.reset();
    st->target_table.reset();
  });
}

AdbcStatusCode QxStatementPrepare(AdbcStatement* statement, AdbcError* error) {
  return Guard(error, [&] {
    auto* st = LiveStatement(statement);
    std::lock_guard lock(st->connection->mutex);
    st->InvalidateActive();
    if (st->target_table) return;
    st->prepared.reset();
    (void)Parsed(*st);
  });
}

AdbcStatusCode QxStatementExecuteQuery(AdbcStatement* statement, ArrowArrayStream* out, int64_t* rows_affected,
                                       AdbcError* error) {
  return Guard(error, [&] {
    auto* st = LiveStatement(statement);
    std::lock_guard lock(st->connection->mutex);
    ExecuteQuery(*st, out, rows_affected);
  });
}

AdbcStatusCode QxStatementExecuteSchema(AdbcStatement* statement, ArrowSchema* schema, AdbcError* error) {
  return Guard(error, [&] {
    auto* st = LiveStatement(statement);
    if (!schema) Fail(ADBC_STATUS_INVALID_ARGUMENT, "output schema is null");
    std::lock_guard lock(st->connection->mutex);
    st->InvalidateActive();
    detail::interop::WriteSchema(ExecuteSchema(*st), schema);
  });
}

AdbcStatusCode QxStatementGetParameterSchema(AdbcStatement* statement, ArrowSchema* schema, AdbcError* error) {
  return Guard(error, [&] {
    auto* st = LiveStatement(statement);
    if (!schema) Fail(ADBC_STATUS_INVALID_ARGUMENT, "output schema is null");
    std::lock_guard lock(st->connection->mutex);
    const auto& statements = Parsed(*st);
    const auto& stmt = statements.back();
    auto types = sql::InferParameterTypes(*st->connection->session, stmt);
    ArrowSchemaInit(schema);
    if (ArrowSchemaSetTypeStruct(schema, static_cast<int64_t>(types.size())) != NANOARROW_OK) {
      schema->release(schema);
      Fail(ADBC_STATUS_INTERNAL, "out of memory");
    }
    for (size_t i = 0; i < types.size(); ++i) {
      auto* child = schema->children[i];
      if (types[i]) {
        ArrowSchema one{};
        detail::interop::WriteSchema(Schema{{{"", *types[i], true, {}}}, {}}, &one);
        schema->children[i]->release(schema->children[i]);
        std::memcpy(child, one.children[0], sizeof(ArrowSchema));
        one.children[0]->release = nullptr;
        one.release(&one);
      } else if (ArrowSchemaSetType(child, NANOARROW_TYPE_NA) != NANOARROW_OK) {
        schema->release(schema);
        Fail(ADBC_STATUS_INTERNAL, "out of memory");
      }
      if (ArrowSchemaSetName(child, "") != NANOARROW_OK) {
        schema->release(schema);
        Fail(ADBC_STATUS_INTERNAL, "out of memory");
      }
    }
  });
}

AdbcStatusCode QxStatementBind(AdbcStatement* statement, ArrowArray* values, ArrowSchema* schema, AdbcError* error) {
  return Guard(error, [&] {
    auto* st = LiveStatement(statement);
    if (!values || !schema) Fail(ADBC_STATUS_INVALID_ARGUMENT, "bound array and schema must not be null");
    auto batch = ImportArray(schema, values);
    st->bound = Table::FromBatches(batch.schema(), {std::move(batch)});
  });
}

AdbcStatusCode QxStatementBindStream(AdbcStatement* statement, ArrowArrayStream* stream, AdbcError* error) {
  return Guard(error, [&] {
    auto* st = LiveStatement(statement);
    if (!stream) Fail(ADBC_STATUS_INVALID_ARGUMENT, "bound stream must not be null");
    std::lock_guard lock(st->connection->mutex);
    auto source = ImportStream(stream);
    st->bound = Materialize(std::move(source), *st->connection->session);
  });
}

AdbcStatusCode QxStatementSetOption(AdbcStatement* statement, const char* key, const char* value, AdbcError* error) {
  return Guard(error, [&] {
    auto* st = LiveStatement(statement);
    const auto k = Required(key, "option key");
    if (k == ADBC_INGEST_OPTION_TARGET_TABLE) {
      st->target_table = std::string(Required(value, "target table"));
      st->sql.reset();
      st->prepared.reset();
    } else if (k == ADBC_INGEST_OPTION_TARGET_CATALOG) {
      st->target_catalog = OptionalString(value);
    } else if (k == ADBC_INGEST_OPTION_TARGET_DB_SCHEMA) {
      st->target_schema = OptionalString(value);
    } else if (k == ADBC_INGEST_OPTION_TEMPORARY) {
      const std::string_view v = Required(value, "temporary");
      if (v == ADBC_OPTION_VALUE_ENABLED) st->temporary = true;
      else if (v == ADBC_OPTION_VALUE_DISABLED) st->temporary = false;
      else Fail(ADBC_STATUS_INVALID_ARGUMENT, "invalid temporary value: " + std::string(v));
    } else if (k == ADBC_INGEST_OPTION_MODE) {
      const std::string_view v = Required(value, "ingest mode");
      if (v == ADBC_INGEST_OPTION_MODE_CREATE) st->mode = IngestMode::Create;
      else if (v == ADBC_INGEST_OPTION_MODE_APPEND) st->mode = IngestMode::Append;
      else if (v == ADBC_INGEST_OPTION_MODE_REPLACE) st->mode = IngestMode::Replace;
      else if (v == ADBC_INGEST_OPTION_MODE_CREATE_APPEND) st->mode = IngestMode::CreateAppend;
      else Fail(ADBC_STATUS_INVALID_ARGUMENT, "invalid ingest mode: " + std::string(v));
    } else {
      Fail(ADBC_STATUS_NOT_IMPLEMENTED, "unknown statement option: " + std::string(k));
    }
  });
}

AdbcStatusCode QxStatementExecutePartitions(AdbcStatement*, ArrowSchema*, AdbcPartitions*, int64_t*,
                                            AdbcError* error) {
  SetError(error, ADBC_STATUS_NOT_IMPLEMENTED, "partitioned execution is not supported");
  return ADBC_STATUS_NOT_IMPLEMENTED;
}

AdbcStatusCode QxStatementSetSubstraitPlan(AdbcStatement*, const uint8_t*, size_t, AdbcError* error) {
  SetError(error, ADBC_STATUS_NOT_IMPLEMENTED, "Substrait plans are not supported");
  return ADBC_STATUS_NOT_IMPLEMENTED;
}

AdbcStatusCode QxStatementCancel(AdbcStatement* statement, AdbcError* error) {
  return Guard(error, [&] {
    auto* st = LiveStatement(statement);
    // Reading `active` here races only with this statement's own execute call, which the
    // ADBC contract forbids running concurrently on one statement except for cancel.
    if (auto active = st->active.load()) {
      if (active->cancel) active->cancel();
    }
    if (st->running.load()) st->connection->session->Cancel();
  });
}

// --- ADBC 1.1 additions ----------------------------------------------------

int ErrorGetDetailCount(const AdbcError*) { return 0; }
AdbcErrorDetail ErrorGetDetail(const AdbcError*, int) { return {nullptr, nullptr, 0}; }

const AdbcError* ErrorFromArrayStream(ArrowArrayStream* stream, AdbcStatusCode* status) {
  if (!stream || stream->release != StreamRelease || !stream->private_data) return nullptr;
  auto& e = StreamExecution(stream);
  if (!e.last_error.release) return nullptr;
  if (status) *status = e.last_status;
  return &e.last_error;
}

template <class Handle>
AdbcStatusCode OptionNotFound(Handle* handle, const char* key, AdbcError* error) {
  return Guard(error, [&] {
    if (!handle || !handle->private_data) Fail(ADBC_STATUS_INVALID_STATE, "handle is not initialized");
    Fail(ADBC_STATUS_NOT_FOUND, "unknown option: " + std::string(key ? key : "(null)"));
  });
}

AdbcStatusCode QxDatabaseGetOption(AdbcDatabase* d, const char* key, char*, size_t*, AdbcError* e) {
  return OptionNotFound(d, key, e);
}
AdbcStatusCode QxDatabaseGetOptionBytes(AdbcDatabase* d, const char* key, uint8_t*, size_t*, AdbcError* e) {
  return OptionNotFound(d, key, e);
}
AdbcStatusCode QxDatabaseGetOptionInt(AdbcDatabase* d, const char* key, int64_t*, AdbcError* e) {
  return OptionNotFound(d, key, e);
}
AdbcStatusCode QxDatabaseGetOptionDouble(AdbcDatabase* d, const char* key, double*, AdbcError* e) {
  return OptionNotFound(d, key, e);
}
AdbcStatusCode QxDatabaseSetOptionBytes(AdbcDatabase*, const char*, const uint8_t*, size_t, AdbcError* e) {
  SetError(e, ADBC_STATUS_NOT_IMPLEMENTED, "binary database options are not supported");
  return ADBC_STATUS_NOT_IMPLEMENTED;
}
AdbcStatusCode QxDatabaseSetOptionInt(AdbcDatabase* d, const char* key, int64_t value, AdbcError* e) {
  const auto text = std::to_string(value);
  return QxDatabaseSetOption(d, key, text.c_str(), e);
}
AdbcStatusCode QxDatabaseSetOptionDouble(AdbcDatabase*, const char*, double, AdbcError* e) {
  SetError(e, ADBC_STATUS_NOT_IMPLEMENTED, "floating-point database options are not supported");
  return ADBC_STATUS_NOT_IMPLEMENTED;
}

AdbcStatusCode QxConnectionGetOption(AdbcConnection* c, const char* key, char* value, size_t* length,
                                     AdbcError* error) {
  return Guard(error, [&] {
    (void)Get<ConnectionState>(c ? c->private_data : nullptr, "connection");
    if (!key || !length) Fail(ADBC_STATUS_INVALID_ARGUMENT, "option key and length must not be null");
    if (std::string_view(key) != ADBC_CONNECTION_OPTION_AUTOCOMMIT)
      Fail(ADBC_STATUS_NOT_FOUND, "unknown option: " + std::string(key));
    const std::string_view enabled = ADBC_OPTION_VALUE_ENABLED;
    const size_t needed = enabled.size() + 1;
    if (value && *length >= needed) {
      std::memcpy(value, enabled.data(), enabled.size());
      value[enabled.size()] = '\0';
    }
    *length = needed;
  });
}
AdbcStatusCode QxConnectionGetOptionBytes(AdbcConnection* c, const char* key, uint8_t*, size_t*, AdbcError* e) {
  return OptionNotFound(c, key, e);
}
AdbcStatusCode QxConnectionGetOptionInt(AdbcConnection* c, const char* key, int64_t*, AdbcError* e) {
  return OptionNotFound(c, key, e);
}
AdbcStatusCode QxConnectionGetOptionDouble(AdbcConnection* c, const char* key, double*, AdbcError* e) {
  return OptionNotFound(c, key, e);
}
AdbcStatusCode QxConnectionSetOptionBytes(AdbcConnection*, const char*, const uint8_t*, size_t, AdbcError* e) {
  SetError(e, ADBC_STATUS_NOT_IMPLEMENTED, "binary connection options are not supported");
  return ADBC_STATUS_NOT_IMPLEMENTED;
}
AdbcStatusCode QxConnectionSetOptionInt(AdbcConnection*, const char*, int64_t, AdbcError* e) {
  SetError(e, ADBC_STATUS_NOT_IMPLEMENTED, "integer connection options are not supported");
  return ADBC_STATUS_NOT_IMPLEMENTED;
}
AdbcStatusCode QxConnectionSetOptionDouble(AdbcConnection*, const char*, double, AdbcError* e) {
  SetError(e, ADBC_STATUS_NOT_IMPLEMENTED, "floating-point connection options are not supported");
  return ADBC_STATUS_NOT_IMPLEMENTED;
}
AdbcStatusCode QxConnectionGetStatistics(AdbcConnection*, const char*, const char*, const char*, char,
                                         ArrowArrayStream*, AdbcError* e) {
  SetError(e, ADBC_STATUS_NOT_IMPLEMENTED, "statistics are not supported");
  return ADBC_STATUS_NOT_IMPLEMENTED;
}
AdbcStatusCode QxConnectionGetStatisticNames(AdbcConnection*, ArrowArrayStream*, AdbcError* e) {
  SetError(e, ADBC_STATUS_NOT_IMPLEMENTED, "statistics are not supported");
  return ADBC_STATUS_NOT_IMPLEMENTED;
}

AdbcStatusCode QxStatementGetOption(AdbcStatement* s, const char* key, char*, size_t*, AdbcError* e) {
  return OptionNotFound(s, key, e);
}
AdbcStatusCode QxStatementGetOptionBytes(AdbcStatement* s, const char* key, uint8_t*, size_t*, AdbcError* e) {
  return OptionNotFound(s, key, e);
}
AdbcStatusCode QxStatementGetOptionInt(AdbcStatement* s, const char* key, int64_t*, AdbcError* e) {
  return OptionNotFound(s, key, e);
}
AdbcStatusCode QxStatementGetOptionDouble(AdbcStatement* s, const char* key, double*, AdbcError* e) {
  return OptionNotFound(s, key, e);
}
AdbcStatusCode QxStatementSetOptionBytes(AdbcStatement*, const char*, const uint8_t*, size_t, AdbcError* e) {
  SetError(e, ADBC_STATUS_NOT_IMPLEMENTED, "binary statement options are not supported");
  return ADBC_STATUS_NOT_IMPLEMENTED;
}
AdbcStatusCode QxStatementSetOptionInt(AdbcStatement*, const char*, int64_t, AdbcError* e) {
  SetError(e, ADBC_STATUS_NOT_IMPLEMENTED, "integer statement options are not supported");
  return ADBC_STATUS_NOT_IMPLEMENTED;
}
AdbcStatusCode QxStatementSetOptionDouble(AdbcStatement*, const char*, double, AdbcError* e) {
  SetError(e, ADBC_STATUS_NOT_IMPLEMENTED, "floating-point statement options are not supported");
  return ADBC_STATUS_NOT_IMPLEMENTED;
}

AdbcStatusCode DriverRelease(AdbcDriver* driver, AdbcError*) {
  if (driver) driver->release = nullptr;
  return ADBC_STATUS_OK;
}

}  // namespace

extern "C" AdbcStatusCode QuixoteAdbcDriverInit(int version, void* raw_driver, AdbcError* error) {
  if (version != ADBC_VERSION_1_0_0 && version != ADBC_VERSION_1_1_0) {
    SetError(error, ADBC_STATUS_NOT_IMPLEMENTED, "only ADBC 1.0.0 and 1.1.0 are supported");
    return ADBC_STATUS_NOT_IMPLEMENTED;
  }
  if (!raw_driver) {
    SetError(error, ADBC_STATUS_INVALID_ARGUMENT, "driver is null");
    return ADBC_STATUS_INVALID_ARGUMENT;
  }
  // Write only the bytes the caller's version defines.
  const size_t size = version == ADBC_VERSION_1_1_0 ? ADBC_DRIVER_1_1_0_SIZE : ADBC_DRIVER_1_0_0_SIZE;
  AdbcDriver driver;
  std::memset(&driver, 0, sizeof(driver));
  driver.release = DriverRelease;
  driver.DatabaseInit = QxDatabaseInit;
  driver.DatabaseNew = QxDatabaseNew;
  driver.DatabaseSetOption = QxDatabaseSetOption;
  driver.DatabaseRelease = QxDatabaseRelease;
  driver.ConnectionCommit = QxConnectionCommit;
  driver.ConnectionGetInfo = QxConnectionGetInfo;
  driver.ConnectionGetObjects = QxConnectionGetObjects;
  driver.ConnectionGetTableSchema = QxConnectionGetTableSchema;
  driver.ConnectionGetTableTypes = QxConnectionGetTableTypes;
  driver.ConnectionInit = QxConnectionInit;
  driver.ConnectionNew = QxConnectionNew;
  driver.ConnectionSetOption = QxConnectionSetOption;
  driver.ConnectionReadPartition = QxConnectionReadPartition;
  driver.ConnectionRelease = QxConnectionRelease;
  driver.ConnectionRollback = QxConnectionRollback;
  driver.StatementBind = QxStatementBind;
  driver.StatementBindStream = QxStatementBindStream;
  driver.StatementExecuteQuery = QxStatementExecuteQuery;
  driver.StatementExecutePartitions = QxStatementExecutePartitions;
  driver.StatementGetParameterSchema = QxStatementGetParameterSchema;
  driver.StatementNew = QxStatementNew;
  driver.StatementPrepare = QxStatementPrepare;
  driver.StatementRelease = QxStatementRelease;
  driver.StatementSetOption = QxStatementSetOption;
  driver.StatementSetSqlQuery = QxStatementSetSqlQuery;
  driver.StatementSetSubstraitPlan = QxStatementSetSubstraitPlan;
  if (version == ADBC_VERSION_1_1_0) {
    driver.ErrorGetDetailCount = ErrorGetDetailCount;
    driver.ErrorGetDetail = ErrorGetDetail;
    driver.ErrorFromArrayStream = ErrorFromArrayStream;
    driver.DatabaseGetOption = QxDatabaseGetOption;
    driver.DatabaseGetOptionBytes = QxDatabaseGetOptionBytes;
    driver.DatabaseGetOptionDouble = QxDatabaseGetOptionDouble;
    driver.DatabaseGetOptionInt = QxDatabaseGetOptionInt;
    driver.DatabaseSetOptionBytes = QxDatabaseSetOptionBytes;
    driver.DatabaseSetOptionDouble = QxDatabaseSetOptionDouble;
    driver.DatabaseSetOptionInt = QxDatabaseSetOptionInt;
    driver.ConnectionCancel = QxConnectionCancel;
    driver.ConnectionGetOption = QxConnectionGetOption;
    driver.ConnectionGetOptionBytes = QxConnectionGetOptionBytes;
    driver.ConnectionGetOptionDouble = QxConnectionGetOptionDouble;
    driver.ConnectionGetOptionInt = QxConnectionGetOptionInt;
    driver.ConnectionGetStatistics = QxConnectionGetStatistics;
    driver.ConnectionGetStatisticNames = QxConnectionGetStatisticNames;
    driver.ConnectionSetOptionBytes = QxConnectionSetOptionBytes;
    driver.ConnectionSetOptionDouble = QxConnectionSetOptionDouble;
    driver.ConnectionSetOptionInt = QxConnectionSetOptionInt;
    driver.StatementCancel = QxStatementCancel;
    driver.StatementExecuteSchema = QxStatementExecuteSchema;
    driver.StatementGetOption = QxStatementGetOption;
    driver.StatementGetOptionBytes = QxStatementGetOptionBytes;
    driver.StatementGetOptionDouble = QxStatementGetOptionDouble;
    driver.StatementGetOptionInt = QxStatementGetOptionInt;
    driver.StatementSetOptionBytes = QxStatementSetOptionBytes;
    driver.StatementSetOptionDouble = QxStatementSetOptionDouble;
    driver.StatementSetOptionInt = QxStatementSetOptionInt;
  }
  std::memcpy(raw_driver, &driver, size);
  return ADBC_STATUS_OK;
}
