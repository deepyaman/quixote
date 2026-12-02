// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "quixote/batch.h"
#include <string_view>

namespace quixote::detail {
// Parquet BYTE_ARRAY has no offset width. The Arrow IPC schema in the footer
// can restore wide offsets for matching physical fields.
std::string EncodeArrowSchema(const Schema&);
struct ArrowFieldHint {
  std::string name;
  std::optional<TypeId> kind;
  bool sorted = false;
  std::vector<ArrowFieldHint> children;
  const ArrowFieldHint* Child(size_t index) const {
    return index < children.size() ? &children[index] : nullptr;
  }
};
std::vector<ArrowFieldHint> ReadArrowHints(std::string_view encoded);
}
