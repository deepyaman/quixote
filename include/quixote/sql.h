// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "quixote/query.h"
#include <map>

namespace quixote {
// SQL names are ASCII case-insensitive. Queries belong to the receiving session.
using SqlCatalog = std::map<std::string, Query>;
}  // namespace quixote
