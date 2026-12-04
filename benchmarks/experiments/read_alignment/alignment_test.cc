// SPDX-License-Identifier: MIT
#include "parquet/page.h"
#include "quixote/error.h"
#include <array>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <stdexcept>
#include <unistd.h>
#include <vector>

using namespace quixote::detail;
using namespace quixote::detail::parquet_scan;
void Check(bool ok, const char* message) {
  if (!ok) throw std::runtime_error(message);
}

int main(int argc, char** argv) {
  if (argc != 3) return 2;
  const bool allocation_only = std::strcmp(argv[2], "allocation") == 0;
  const std::size_t alignment = allocation_only ? 4096 : std::stoul(argv[2]);
  int fd = ::open(argv[1], O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
  if (fd < 0) return 2;
  try {
    // Literal DATA_PAGE header from the independently written agreed fixture.
    const unsigned char header[] = {0x15,0,0x15,0x80,0xc4,0x13,0x15,0x80,0xc4,0x13,
      0x2c,0x15,0xc0,0xb8,2,0x15,0,0x15,6,0x15,6,0,0};
    Check(::write(fd, "PAR1", 4) == 4, "prefix write");
    for (int page = 0; page < 2; ++page) {
      std::vector<unsigned char> payload(160000, page ? 0x62 : 0x31);
      Check(::write(fd, header, sizeof(header)) == sizeof(header), "header write");
      Check(::write(fd, payload.data(), payload.size()) == 160000, "payload write");
    }
    auto ledger = std::make_shared<MemoryLedger>();
    auto budget = std::make_shared<QueryBudget>(ledger, 336430);
    std::array<Buffer, 2> retained;
    uint64_t reads = 0, bytes = 0;
    {
      PageInput input(budget, 4, 320046);
      for (int page = 0; page < 2; ++page) {
        while (!input.Prepare()) {
          const auto output = input.read_buffer();
          const auto offset = input.read_offset();
          // The final mandatory-only tail deliberately keeps its full span.
          if (reads < 2) {
            const auto expected = allocation_only ? 0 : uint64_t(offset) % alignment;
            Check(uintptr_t(output.data()) % alignment == expected,
                  allocation_only ? "read destination is not allocation aligned" :
                                    "read destination is not congruent with file offset");
          }
          Check(offset >= 4 && output.size() <= 320050 - uint64_t(offset), "read range");
          Check(::pread(fd, output.data(), output.size(), offset) == ssize_t(output.size()), "read");
          ++reads; bytes += output.size();
          input.CompleteRead();
        }
        auto decoded = input.Take();
        Check(decoded.type == 0 && decoded.num_values == 20000 && decoded.data.size() == 160000,
              "page framing");
        retained[page] = std::move(decoded.data);
      }
    }
    Check(reads == 3 && bytes == 320046, "read volume changed");
    Check(ledger->stats().working_live_bytes == 336430, "full capacity not charged");
    ::close(fd);
    fd = -1;
    for (int page = 0; page < 2; ++page) {
      for (std::size_t i = 0; i < retained[page].size(); ++i)
        Check(retained[page].data()[i] == std::byte(page ? 0x62 : 0x31), "retained payload changed");
      retained[page].Export();
    }
    Check(ledger->stats().working_live_bytes == 0 && ledger->stats().held_bytes == 336430,
          "handoff did not preserve full charge");
    budget.reset();
    retained = {};
    Check(ledger->stats().held_bytes == 0 && ledger->stats().active_reserved_bytes == 0,
          "memory did not drain");
    std::cout << "congruence, literal pages, retained aliases and full capacity verified\n";
    return 0;
  } catch (const std::exception& error) {
    if (fd >= 0) ::close(fd);
    std::cerr << error.what() << '\n';
    return 1;
  }
}
