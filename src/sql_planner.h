// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "sql_parser.h"
#include <functional>
#include "quixote/sql.h"

namespace quixote::sql {
using TableLookup = std::function<std::optional<Query>(const std::string&)>;
Query Plan(const Session& session, const Select& select, const TableLookup& lookup);
}  // namespace quixote::sql
