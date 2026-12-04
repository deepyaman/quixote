// SPDX-License-Identifier: MIT
#include "page.h"
#include "check.h"
#include "quixote/error.h"
#include <array>
#include <bit>
#include <cstring>
#include <iostream>
#include <string_view>
#include <vector>

using namespace quixote;
using namespace quixote::detail;
using namespace quixote::detail::parquet_scan;

// Literal Thrift compact V1 header: required PLAIN int64, 10,000 values,
// 80,000 uncompressed/compressed bytes, RLE definition/repetition encoding.
constexpr std::array<uint8_t, 23> kHeader{
    0x15,0,0x15,0x80,0xe2,0x09,0x15,0x80,0xe2,0x09,0x2c,
    0x15,0xa0,0x9c,0x01,0x15,0,0x15,0x06,0x15,0x06,0,0};

std::vector<std::byte> FileBytes(bool large_header = false) {
  std::vector<std::byte> bytes(13, std::byte{0x7d});
  for (auto b : kHeader) bytes.push_back(std::byte{b});
  if (large_header) {
    bytes.pop_back();
    // Unknown field 10, binary, with 20,000 bytes; forces header continuation.
    for (auto b : {0x58,0xa0,0x9c,0x01}) bytes.push_back(std::byte(b));
    bytes.resize(bytes.size() + 20000, std::byte{0x71});
    bytes.push_back(std::byte{0});
  }
  for (int64_t i = 0; i < 10000; ++i) {
    uint64_t value = std::bit_cast<uint64_t>(17 * i - 1000);
    for (unsigned shift = 0; shift < 64; shift += 8)
      bytes.push_back(std::byte((value >> shift) & 255));
  }
  return bytes;
}

struct Reader {
  std::vector<std::byte> bytes;
  std::shared_ptr<MemoryLedger> ledger = std::make_shared<MemoryLedger>();
  std::shared_ptr<QueryBudget> budget;
  std::size_t calls = 0;
  const std::byte* first_buffer = nullptr;
  explicit Reader(uint64_t limit = 1 << 20, bool header = false)
      : bytes(FileBytes(header)), budget(std::make_shared<QueryBudget>(ledger, limit)) {}
  void Fill(PageInput& input, std::size_t portion = SIZE_MAX) {
    ++calls;
    auto out = input.read_buffer();
    if (!first_buffer) first_buffer = out.data();
    const auto count = std::min(portion, out.size());
    CHECK(input.read_offset() >= 13);
    CHECK(uint64_t(input.read_offset()) + count <= bytes.size());
    std::memcpy(out.data(), bytes.data() + input.read_offset(), count);
    input.AdvanceRead(count);
  }
};

int64_t Sum(const Page& page) {
  int64_t total = 0;
  for (const auto* fragment : {&page.data, &page.continuation}) {
    CHECK(fragment->size() % 8 == 0);
    for (std::size_t i = 0; i < fragment->size(); i += 8) {
      uint64_t word = 0;
      for (unsigned b = 0; b < 8; ++b)
        word |= uint64_t(uint8_t(fragment->data()[i + b])) << (8 * b);
      total += std::bit_cast<int64_t>(word);
    }
  }
  return total;
}

void CheckPage(const Page& page, int64_t first = -1000) {
  CHECK(page.num_values == 10000);
  CHECK(page.data.size() + page.continuation.size() == 80000);
  auto expected = FileBytes();
  const auto word = std::bit_cast<uint64_t>(first);
  for (unsigned b = 0; b < 8; ++b) expected[36 + b] = std::byte((word >> (8 * b)) & 255);
  CHECK(std::memcmp(page.data.data(), expected.data() + 36, page.data.size()) == 0);
  if (page.continuation.size())
    CHECK(std::memcmp(page.continuation.data(), expected.data() + 36 + page.data.size(),
                      page.continuation.size()) == 0);
  CHECK(Sum(page) == 839915000 + first + 1000);
}

int main(int argc, char** argv) {
  CHECK(argc == 2);
  const std::string_view mode = argv[1];
  if (mode == "contiguous") {
    Reader reader;
    PageInput input(reader.budget, 13, reader.bytes.size() - 13);
    while (!input.Prepare()) reader.Fill(input);
    auto page = input.Take();
    CheckPage(page);
    CHECK(!page.continuation.size());
  } else if (mode == "prefix" || mode == "partial" || mode == "header" ||
             mode == "word4" || mode == "word16") {
    Reader reader(1 << 20, mode == "header");
    PageInput input(reader.budget, 13, reader.bytes.size() - 13);
    const uint8_t width = mode == "word4" ? 4 : mode == "word16" ? 16 : 8;
    while (!input.PrepareFragments(width)) {
      if (mode == "partial") {
        const auto initialized = input.buffered_payload();
        if (!initialized.empty()) CHECK(initialized.size() == 16360);
        while (input.pending()) {
          reader.Fill(input, 97);
          if (input.pending()) CHECK(input.buffered_payload().size() == initialized.size());
        }
      } else reader.Fill(input);
    }
    auto page = input.Take();
    CheckPage(page);
    CHECK(page.data.size() > 0 && page.continuation.size() > 0);
    if (mode != "header") {
      CHECK(page.data.data() == reader.first_buffer + 23);
      CHECK(page.data.size() == (width == 16 ? 16352 : 16360));
      CHECK(page.continuation.size() == (width == 16 ? 63648 : 63640));
    } else CHECK(reader.calls >= 3);
  } else if (mode == "retained") {
    Reader reader;
    auto copy = reader.bytes;
    for (int n = 1; n <= 2; ++n) {
      copy[36] = std::byte(n * 101);
      std::fill(copy.begin() + 37, copy.begin() + 44, std::byte{0});
      reader.bytes.insert(reader.bytes.end(), copy.begin() + 13, copy.end());
    }
    std::array<Page, 3> pages;
    constexpr std::array<int64_t, 3> first_values{-1000, 101, 202};
    {
      PageInput input(reader.budget, 13, reader.bytes.size() - 13);
      for (std::size_t p = 0; p < pages.size(); ++p) {
        while (!input.PrepareFragments(8)) reader.Fill(input);
        pages[p] = input.Take();
        CheckPage(pages[p], first_values[p]);
      }
    }
    reader.budget->Close();
    for (std::size_t p = 0; p < pages.size(); ++p) CheckPage(pages[p], first_values[p]);
    pages = {};
    CHECK(reader.ledger->stats().working_live_bytes == 0);
    CHECK(reader.ledger->stats().held_bytes == 0);
  } else if (mode == "skip") {
    Reader reader;
    const auto copy = reader.bytes;
    reader.bytes.insert(reader.bytes.end(), copy.begin() + 13, copy.end());
    PageInput input(reader.budget, 13, reader.bytes.size() - 13);
    while (!input.Prepare(true)) reader.Fill(input);
    input.Skip();
    while (!input.PrepareFragments(8)) reader.Fill(input);
    CheckPage(input.Take());
    CHECK(reader.calls == 3);
  } else if (mode == "small") {
    Reader reader;
    reader.bytes.assign(13, std::byte{0});
    constexpr std::array<uint8_t, 17> header{
      0x15,0,0x15,0x40,0x15,0x40,0x2c,0x15,0x08,0x15,0,0x15,0x06,0x15,0x06,0,0};
    for (auto b : header) reader.bytes.push_back(std::byte{b});
    reader.bytes.resize(reader.bytes.size() + 32, std::byte{0});
    PageInput input(reader.budget, 13, reader.bytes.size() - 13);
    while (!input.PrepareFragments(8)) reader.Fill(input);
    auto page = input.Take();
    CHECK(page.data.size() == 32 && page.continuation.size() == 0);
    CHECK(Sum(page) == 0);
  } else if (mode == "truncated" || mode == "budget") {
    Reader reader(mode == "budget" ? 32768 : 1 << 20);
    bool failed = false;
    {
      PageInput input(reader.budget, 13, reader.bytes.size() - 13 - (mode == "truncated"));
      try {
        while (!input.PrepareFragments(8)) reader.Fill(input);
      } catch (const EngineError& error) {
        CHECK(error.code() == (mode == "budget" ? ErrorCode::ResourceLimit : ErrorCode::Invalid));
        failed = true;
      }
    }
    CHECK(failed);
    CHECK(reader.ledger->stats().working_live_bytes == 0);
  } else if (mode == "width") {
    Reader reader;
    for (uint8_t width : {0, 3, 32}) {
      PageInput input(reader.budget, 13, reader.bytes.size() - 13);
      bool failed = false;
      try { input.PrepareFragments(width); }
      catch (const EngineError& error) { CHECK(error.code() == ErrorCode::Invalid); failed = true; }
      CHECK(failed);
    }
  } else CHECK(false);
  std::cout << mode << ": passed\n";
}
