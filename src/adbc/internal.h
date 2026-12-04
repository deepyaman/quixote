// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <arrow-adbc/adbc.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "quixote/error.h"
#include "quixote/query.h"
#include "quixote/runtime.h"
#include "quixote/sql.h"

namespace quixote::adbc {

// Error raised inside the driver with an exact ADBC status.
struct DriverError {
  AdbcStatusCode code;
  std::string message;
};
[[noreturn]] void Fail(AdbcStatusCode code, std::string message);

AdbcStatusCode StatusFromEngine(ErrorCode code) noexcept;
// Writes message and status into a caller-owned AdbcError. Accepts null.
void SetError(AdbcError* error, AdbcStatusCode code, std::string_view message) noexcept;
// Runs fn, converting every exception into an ADBC status and error message.
AdbcStatusCode Guard(AdbcError* error, const std::function<void()>& fn) noexcept;

// Single-batch stream that owns an exported schema and array (metadata results).
void ExportSingleBatch(ArrowSchema* schema, ArrowArray* array, ArrowArrayStream* out);

// Metadata result builders (metadata.cc). Each writes a complete stream to out.
void GetInfo(const uint32_t* info_codes, size_t length, ArrowArrayStream* out);
void GetTableTypes(ArrowArrayStream* out);
struct ObjectFilter {
  int depth = ADBC_OBJECT_DEPTH_ALL;
  std::optional<std::string> catalog, db_schema, table_name, column_name;
  std::optional<std::vector<std::string>> table_types;
};
void GetObjects(const std::vector<CatalogEntry>& entries, const ObjectFilter& filter, ArrowArrayStream* out);
// SQL LIKE-style pattern match used by GetObjects filters (% and _ wildcards).
bool MatchPattern(std::string_view pattern, std::string_view value);

}  // namespace quixote::adbc
