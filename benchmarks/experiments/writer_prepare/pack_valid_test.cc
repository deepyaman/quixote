// SPDX-License-Identifier: MIT
#include "pack_valid.h"
#include "check.h"
#include <array>
#include <cstring>
#include <vector>

int main() {
  using namespace quixote::detail::writer_prepare;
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
