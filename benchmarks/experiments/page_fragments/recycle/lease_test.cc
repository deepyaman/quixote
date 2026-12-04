// SPDX-License-Identifier: MIT
#include "page.h"
#include "allocation_observer.h"
#include "check.h"
#include "quixote/error.h"
#include <array>
#include <cstring>
#include <iostream>
#include <string_view>
#include <vector>

using namespace quixote;
using namespace quixote::detail;
using namespace quixote::detail::parquet_scan;

namespace {
constexpr std::array<uint8_t, 23> header{
  0x15,0,0x15,0x80,0xe2,0x09,0x15,0x80,0xe2,0x09,0x2c,
  0x15,0xa0,0x9c,0x01,0x15,0,0x15,0x06,0x15,0x06,0,0};

struct Fixture {
  std::vector<std::byte> bytes{13, std::byte{0x7d}};
  std::vector<std::size_t> payloads;
  explicit Fixture(bool resize) {
    for (unsigned page = 0; page < 9; ++page) {
      for (auto b : header) bytes.push_back(std::byte(b));
      if (resize && page % 2) {
        bytes.pop_back();
        // Unknown compact binary field 10: 20,000 bytes on the first odd page,
        // 200,000 thereafter, forcing both reusable and growing headers.
        bytes.push_back(std::byte{0x58});
        const auto large = page > 1;
        for (auto b : large ? std::array{0xc0,0x9a,0x0c} : std::array{0xa0,0x9c,0x01})
          bytes.push_back(std::byte(b));
        bytes.resize(bytes.size() + (large ? 200000 : 20000), std::byte{0x71});
        bytes.push_back(std::byte{0});
      }
      payloads.push_back(bytes.size());
      bytes.resize(bytes.size() + 80000, std::byte(0x31 + page));
      bytes.back() = std::byte(0xa0 + page);
    }
  }
  void Fill(PageInput& input, bool partial) const {
    do {
      auto bytes_out = input.read_buffer();
      const auto count = partial ? std::min<std::size_t>(97, bytes_out.size()) : bytes_out.size();
      CHECK(input.read_offset() >= 13 && uint64_t(input.read_offset()) + count <= bytes.size());
      std::memcpy(bytes_out.data(), bytes.data() + input.read_offset(), count);
      input.AdvanceRead(count);
    } while (input.pending());
  }
  void Check(const Page& page, std::size_t ordinal) const {
    CHECK(page.num_values == 10000 && page.data.size() + page.continuation.size() == 80000);
    CHECK(std::memcmp(page.data.data(), bytes.data() + payloads[ordinal], page.data.size()) == 0);
    if (page.continuation.size())
      CHECK(std::memcmp(page.continuation.data(), bytes.data() + payloads[ordinal] + page.data.size(),
                        page.continuation.size()) == 0);
  }
};
}

int main(int argc, char** argv) {
  CHECK(argc == 2);
  const std::string_view mode(argv[1]);
  CHECK(mode == "reuse" || mode == "retained" || mode == "exported" ||
        mode == "partial" || mode == "resize" || mode == "budget");
  ResetPageAllocations();
  Fixture fixture(mode == "resize");
  auto ledger = std::make_shared<MemoryLedger>();
  auto budget = std::make_shared<QueryBudget>(ledger, mode == "budget" ? 160047 : 1 << 20);
  Page retained;
  bool failed = false;
  {
    PageInput input(budget, 13, fixture.bytes.size() - 13);
    try {
      for (std::size_t index = 0; index < 9; ++index) {
        while (!input.PrepareFragments(8)) fixture.Fill(input, mode == "partial");
        const auto page = input.Take();
        fixture.Check(page, index);
        if (index == 0 && mode == "retained") retained = page;
        if (index == 0 && mode == "exported") {
          page.data.Export();
          page.continuation.Export();
        }
        if (mode == "retained") fixture.Check(retained, 0);
      }
    } catch (const EngineError& error) {
      CHECK(mode == "budget" && error.code() == ErrorCode::ResourceLimit);
      failed = true;
    }
    if (mode != "retained") {
      // Completed columns must release spare capacity even while the cursor lives.
      if (!failed) CHECK(ledger->stats().working_live_bytes == 0);
    }
  }
  if (mode == "retained") { fixture.Check(retained, 0); retained = {}; }
  CHECK(failed == (mode == "budget"));
  const auto stats = PageAllocations();
  CHECK(stats.live_bytes == 0 && ledger->stats().working_live_bytes == 0 && ledger->stats().held_bytes == 0);
  if (mode == "reuse" || mode == "partial") {
    CHECK(stats.allocations == 3 && stats.allocated_bytes == 176432);
    CHECK(stats.peak_bytes == 160048);
  } else if (mode == "retained" || mode == "exported") {
    CHECK(stats.allocations == 4);
  } else if (mode == "resize") {
    CHECK(stats.peak_bytes <= 393216);
  }
  std::cout << mode << ": passed\n";
}
