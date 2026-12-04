// SPDX-License-Identifier: MIT
#include "parquet/page.h"
#include "executor.h"
#include "quixote/error.h"
#include <array>
#include <cstring>
#include <exception>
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
  if (argc != 2) return 2;
  int fd = ::open(argv[1], O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
  if (fd < 0) return 2;
  try {
    const unsigned char header[] = {0x15,0,0x15,0x80,0xc4,0x13,0x15,0x80,0xc4,0x13,
      0x2c,0x15,0xc0,0xb8,2,0x15,0,0x15,6,0x15,6,0,0};
    Check(::write(fd, "PAR1", 4) == 4, "prefix write");
    for (int page = 0; page < 2; ++page) {
      std::vector<unsigned char> payload(160000, page ? 0x62 : 0x31);
      Check(::write(fd, header, sizeof(header)) == sizeof(header), "header write");
      Check(::write(fd, payload.data(), payload.size()) == 160000, "payload write");
    }
    auto pool = MakeThreadPool(1);
    auto ledger = std::make_shared<MemoryLedger>();
    auto budget = std::make_shared<QueryBudget>(ledger, 336430);
    std::array<Buffer, 2> retained;
    uint64_t reads = 0, bytes = 0;
    {
      PageInput input(budget, 4, 320046);
      for (int page = 0; page < 2; ++page) {
        while (true) {
          const auto before = ledger->stats().working_live_bytes;
          if (input.Prepare()) break;
          Check(input.pending(), "requested read is not pending");
          Check(ledger->stats().working_live_bytes == before,
                "CPU preparation allocated read storage");
          std::exception_ptr error;
          Check(pool->Submit([&] {
            try {
              Check(pool->IsWorker(), "read did not execute on pool worker");
              const auto output = input.read_buffer();
              const auto offset = input.read_offset();
              Check(offset >= 4 && output.size() <= 320050 - uint64_t(offset), "read range");
              Check(::pread(fd, output.data(), output.size(), offset) == ssize_t(output.size()), "read");
              ++reads; bytes += output.size();
            } catch (...) { error = std::current_exception(); }
          }), "I/O submission rejected");
          pool->Drain();
          if (error) std::rethrow_exception(error);
          input.CompleteRead();
          Check(!input.pending(), "completed read remains pending");
        }
        auto decoded = input.Take();
        Check(decoded.type == 0 && decoded.num_values == 20000 && decoded.data.size() == 160000,
              "page framing");
        retained[page] = std::move(decoded.data);
      }
    }
    Check(reads == 3 && bytes == 320046, "read volume changed");
    Check(ledger->stats().working_live_bytes == 336430, "full capacity not charged");
    ::close(fd); fd = -1;
    for (int page = 0; page < 2; ++page) {
      for (std::size_t i = 0; i < retained[page].size(); ++i)
        Check(retained[page].data()[i] == std::byte(page ? 0x62 : 0x31), "retained payload changed");
      retained[page].Export();
    }
    Check(ledger->stats().working_live_bytes == 0 && ledger->stats().held_bytes == 336430,
          "handoff did not preserve full charge");
    retained = {}; budget.reset();
    Check(ledger->stats().held_bytes == 0 && ledger->stats().active_reserved_bytes == 0,
          "memory did not drain");

    // The initial 16 KiB request fits the file, but exceeds this real budget.
    // CPU preparation must still succeed; materialization must fail on I/O.
    auto small = std::make_shared<QueryBudget>(ledger, 16383);
    {
      PageInput input(small, 4, 320046);
      Check(!input.Prepare() && input.pending(), "budget failure occurred before I/O");
      Check(ledger->stats().working_live_bytes == 0, "request charged unallocated bytes");
      std::exception_ptr error;
      bool reached_read = false;
      Check(pool->Submit([&] {
        try { (void)input.read_buffer(); reached_read = true; }
        catch (...) { error = std::current_exception(); }
      }), "failure submission rejected");
      pool->Drain();
      Check(error && !reached_read, "allocation failure reached file read");
      bool limited = false;
      try { std::rethrow_exception(error); }
      catch (const quixote::EngineError& failure) {
        limited = failure.code() == quixote::ErrorCode::ResourceLimit;
      }
      Check(limited, "wrong I/O allocation error");
    }
    small.reset();
    Check(ledger->stats().working_live_bytes == 0 && ledger->stats().active_reserved_bytes == 0,
          "failed I/O allocation did not drain");
    pool->Close();
    std::cout << "deferred allocation, literal pages, aliases, budget failure and drain verified\n";
    return 0;
  } catch (const std::exception& error) {
    if (fd >= 0) ::close(fd);
    std::cerr << error.what() << '\n';
    return 1;
  }
}
