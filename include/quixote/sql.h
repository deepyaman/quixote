// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "quixote/query.h"

namespace quixote {

// SQL names match ASCII case-insensitively with preserved display casing.
// Queries in SqlCatalog must belong to the receiving session.
using SqlCatalog = std::map<std::string, Query>;

enum class CatalogObjectKind : uint8_t { Table, View };

struct CatalogEntry {
  std::string catalog;
  std::string schema;
  std::string name;
  CatalogObjectKind kind;
  Schema table_schema;
};

struct SqlExecutionResult {
  std::optional<Table> table;
  int64_t rows_affected = -1;
};

}  // namespace quixote
