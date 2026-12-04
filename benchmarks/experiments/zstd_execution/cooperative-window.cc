// SPDX-License-Identifier: MIT
#include "parquet/column.h"
#include "quixote/error.h"
#include <zstd.h>
#include <array>
#include <iostream>
#include <limits>

int main() {
  using namespace quixote;
  using namespace quixote::detail;
  // A valid non-single-segment frame advertising a 3.75 GiB window, with four
  // raw bytes. Its declared window does not require allocating a large output.
  const unsigned char frame[] = {0x28, 0xb5, 0x2f, 0xfd, 0, 0xaf,
                                0x21, 0, 0, 7, 11, 22, 33};
  const std::array<std::byte, 4> expected{std::byte{7}, std::byte{11},
                                       std::byte{22}, std::byte{33}};
  std::array<std::byte, 4> output{};
  const auto old = ZSTD_decompress(output.data(), output.size(), frame, sizeof(frame));
  if (ZSTD_isError(old) || old != output.size() || output != expected) return 2;
  auto ledger = std::make_shared<MemoryLedger>();
  auto budget = std::make_shared<QueryBudget>(ledger, 1 << 20);
  try {
    parquet_scan::ZstdDecoder decoder(budget);
    decoder.Begin({reinterpret_cast<const std::byte*>(frame), sizeof(frame)}, output);
    auto bytes = std::numeric_limits<std::size_t>::max();
    if (!decoder.Advance(bytes) || output != expected) return 3;
  } catch (const EngineError& error) {
    std::cout << "parent decoded [7, 11, 22, 33]; candidate rejected: " << error.what() << '\n';
    return error.code() == ErrorCode::Invalid && ledger->stats().working_live_bytes == 0 ? 1 : 4;
  }
  return 0;
}
