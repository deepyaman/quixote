// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "quixote/batch.h"
#include <string_view>

namespace quixote::detail {
// Parquet BYTE_ARRAY has no offset width. The Arrow IPC schema in the footer
// can restore wide offsets for matching physical fields.
std::string EncodeArrowSchema(const Schema&);
using LargeFields = std::vector<std::pair<std::string, Type>>;
LargeFields ReadLargeFields(std::string_view encoded);
}
