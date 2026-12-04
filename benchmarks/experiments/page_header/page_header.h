// SPDX-License-Identifier: MIT
#pragma once
#include <optional>
#include "page.h"

namespace quixote::detail::parquet_scan {
inline constexpr std::size_t kMaxPageHeader = 16 << 20;
struct ParsedPageHeader {
  Page page;
  std::size_t bytes;
  uint32_t compressed_size;
};
// An incomplete prefix needs more input. Malformed framing throws Invalid.
std::optional<ParsedPageHeader> ParsePageHeader(std::span<const std::byte> input);
}  // namespace quixote::detail::parquet_scan
