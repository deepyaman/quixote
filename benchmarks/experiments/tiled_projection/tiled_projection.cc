// SPDX-License-Identifier: MIT
#include "tiled_projection.h"
#include "masked_projection.h"
#include "quixote/error.h"
#include <algorithm>

namespace quixote::detail {
uint64_t AddTiledMasksInt64(const std::byte* predicate, const std::byte* left,
    const std::byte* right, uint64_t rows, int64_t literal, bool less,
    uint64_t capacity, uint64_t tile_rows, std::span<uint64_t> scratch, std::byte* output) {
  if (tile_rows == 0 || tile_rows > 65536 ||
      scratch.size() < (std::min(rows, tile_rows) + 63) / 64)
    throw EngineError(ErrorCode::Invalid, "tile size or mask scratch is invalid");
  uint64_t written = 0;
  for (uint64_t begin = 0; begin < rows;) {
    const auto count = std::min(tile_rows, rows - begin);
    const auto tile_selected = SelectInt64Masks(predicate + begin * 8, count, literal, less, scratch.data());
    if (tile_selected > capacity - written)
      throw EngineError(ErrorCode::Internal, "predicate matches exceed output capacity");
    if (tile_selected)
      AddMaskedInt64(left + begin * 8, right + begin * 8, count, scratch.data(), tile_selected,
          output + written * 8);
    written += tile_selected;
    begin += count;
  }
  return written;
}
}
