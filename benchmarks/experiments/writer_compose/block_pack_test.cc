// SPDX-License-Identifier: MIT
#include "pack_valid.h"
#include "check.h"
#include <array>
#include <cstring>
#include <vector>

void SelectedPrefixes() {
  using namespace quixote::detail::parquet_write;
  constexpr std::array<uint64_t, 9> input_values{999, 10, 999, 20, 30, 999, 40, 50, 999};
  constexpr std::array<uint64_t, 5> selected{10, 20, 30, 40, 50};
  constexpr std::array<unsigned, 10> prefix_count{0, 0, 1, 1, 2, 3, 3, 4, 5, 5};
  constexpr std::array<unsigned, 6> consumed_to_fill{0, 2, 4, 5, 7, 8};
  constexpr std::array<bool, 9> present{false, true, false, true, true, false, true, true, false};
  for (unsigned mode = 0; mode != 3; ++mode) {
    for (unsigned offset = 0; offset != 8; ++offset) {
      for (unsigned length = 0; length <= input_values.size(); ++length) {
        for (unsigned capacity = 0; capacity <= 6; ++capacity) {
          for (unsigned alignment = 0; alignment != 4; ++alignment) {
            std::vector<std::byte> input(alignment + length * 8);
            if (length) std::memcpy(input.data() + alignment, input_values.data(), length * 8);
            std::vector<uint8_t> validity((offset + length + 7) / 8, 0);
            for (unsigned row = 0; row < length; ++row)
              if (mode == 0 && present[row]) validity[(offset + row) / 8] |= 1U << ((offset + row) % 8);
            const auto wanted = std::min(capacity, mode == 0 ? prefix_count[length] : mode == 1 ? length : 0);
            const auto consumed = capacity == 0 ? 0 : wanted < capacity ? length :
                                  mode == 1 ? wanted : consumed_to_fill[wanted];
            for (auto select : {SelectValuesScalar, SelectValuesNative}) {
              std::vector<std::byte> output(alignment + capacity * 8 + 1, std::byte{0xa5});
              const auto result = select(input.data() + alignment, mode == 1 ? nullptr : validity.data(),
                  offset, length, output.data() + alignment, capacity);
              CHECK(result.values == wanted && result.rows == consumed);
              if (wanted) CHECK(std::memcmp(output.data() + alignment,
                  mode == 1 ? input_values.data() : selected.data(), wanted * 8) == 0);
              for (unsigned byte = 0; byte < alignment; ++byte) CHECK(output[byte] == std::byte{0xa5});
              CHECK(output.back() == std::byte{0xa5});
            }
          }
        }
      }
    }
  }
}
int main() {
  SelectedPrefixes();
  using namespace quixote::detail::parquet_write;
  constexpr std::array<uint64_t, 9> values{
      0x0123456789abcdef, 0xfedcba9876543210, 0x1122334455667788,
      0x99aabbccddeeff00, 0x00000000ffffffff, 0xffffffff00000000,
      0x8000000000000001, 0x7ffffffffffffffe, 0xdeadbeefcafebabe};
  for (bool absent : {false, true}) {
    for (unsigned mask = 0; mask != 16; ++mask) {
      if (absent && mask != 15) continue;
      for (unsigned offset = 0; offset != 8; ++offset) {
        for (unsigned level_offset = 0; level_offset != 8; ++level_offset) {
          for (unsigned length = 0; length <= values.size(); ++length) {
            std::vector<std::byte> input(3 + length * 8);
            std::memcpy(input.data() + 3, values.data(), length * 8);
            std::vector<uint8_t> bitmap((offset + length + 7) / 8, 0);
            std::vector<uint64_t> expected;
            for (unsigned i = 0; i < length; ++i) {
              if (mask & (1U << (i % 4))) {
                bitmap[(offset + i) / 8] |= 1U << ((offset + i) % 8);
                expected.push_back(values[i]);
              }
            }
            for (auto pack : {PackScalar, PackNative}) {
              std::vector<std::byte> output(length * 8 + 2, std::byte{0xa5});
              std::vector<uint8_t> levels((level_offset + length + 7) / 8, 255);
              for (unsigned i = 0; i < length; ++i)
                levels[(level_offset + i) / 8] &= ~(1U << ((level_offset + i) % 8));
              const auto count = pack(input.data() + 3, absent ? nullptr : bitmap.data(),
                                      offset, length, output.data() + 1, levels.data(), level_offset);
              CHECK(count == expected.size());
              if (!expected.empty())
                CHECK(std::memcmp(output.data() + 1, expected.data(), expected.size() * 8) == 0);
              CHECK(output.front() == std::byte{0xa5} && output.back() == std::byte{0xa5});
              for (unsigned i = 0; i < levels.size() * 8; ++i) {
                const bool wanted = i < level_offset || i >= level_offset + length ||
                                    (mask & (1U << ((i - level_offset) % 4)));
                CHECK(bool(levels[i / 8] & (1U << (i % 8))) == wanted);
              }
            }
          }
        }
      }
    }
  }
}
