// SPDX-License-Identifier: MIT
#include "page.h"
#include "file.h"
#include "file_metadata.h"
#include "check.h"
#if defined(QUIXOTE_PAGE_OBSERVER)
#include "allocation_observer.h"
#endif
#include <barrier>
#include <bit>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <iomanip>
#include <iostream>
#include <thread>
#include <vector>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/uio.h>
#endif

using namespace quixote;
using namespace quixote::detail;
using namespace quixote::detail::parquet_scan;

namespace {
struct Descriptor {
  int fd;
  int64_t size;
  explicit Descriptor(const char* path) {
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) throw std::runtime_error(std::strerror(errno));
    struct stat s;
    if (fstat(fd, &s) < 0) { close(fd); throw std::runtime_error("file size failed"); }
    size = s.st_size;
  }
  ~Descriptor() { close(fd); }
};
struct Counts {
  uint64_t calls = 0, available_calls = 0, fallback_calls = 0, read_bytes = 0;
  uint64_t pages = 0, payload_bytes = 0, rows = 0, checksum = 0;
};
class Reader final : public File {
 public:
  Reader(const Descriptor& file, Counts& counts) : file_(file), counts_(counts) {}
  int64_t size() const override { return file_.size; }
  bool CanReadAvailable() const noexcept override {
#if defined(__linux__)
    return true;
#else
    return false;
#endif
  }
  std::size_t ReadAvailable(int64_t offset, std::span<std::byte> bytes) const override {
#if defined(__linux__)
    ++counts_.calls; ++counts_.available_calls;
    iovec range{bytes.data(), bytes.size()};
    const auto got = preadv2(file_.fd, &range, 1, offset, RWF_NOWAIT);
    if (got < 0) {
      if (errno == EAGAIN || errno == EINTR || errno == EOPNOTSUPP) return 0;
      throw std::runtime_error(std::strerror(errno));
    }
    if (!got) throw std::runtime_error("unexpected file truncation");
    counts_.read_bytes += got;
    return static_cast<std::size_t>(got);
#else
    return 0;
#endif
  }
  void Read(int64_t offset, std::span<std::byte> bytes) const override {
    while (!bytes.empty()) {
      ++counts_.calls; ++counts_.fallback_calls;
      const auto got = pread(file_.fd, bytes.data(), bytes.size(), offset);
      if (got < 0) { if (errno == EINTR) continue; throw std::runtime_error(std::strerror(errno)); }
      if (!got) throw std::runtime_error("unexpected file truncation");
      counts_.read_bytes += got;
      offset += got;
      bytes = bytes.subspan(got);
    }
  }
 private:
  const Descriptor& file_;
  Counts& counts_;
};

uint64_t Word(const std::byte* data) {
  uint64_t word;
  std::memcpy(&word, data, 8);
  if constexpr (std::endian::native == std::endian::big) word = __builtin_bswap64(word);
  return word;
}

void Scan(const Descriptor& file, const FileMetadata& metadata,
          const std::shared_ptr<QueryBudget>& budget, bool fragments,
          bool validate, Counts& counts) {
  Reader reader(file, counts);
  for (const auto& group : metadata.groups) {
    for (std::size_t column = 0; column < group.columns.size(); ++column) {
      const auto& range = group.columns[column];
      range.Validate(group.rows, metadata.footer_start);
      CHECK(range.codec == Codec::Uncompressed);
      PageInput input(budget, range.offset, range.length);
      int64_t rows = 0;
      while (rows < group.rows) {
        for (;;) {
          bool ready;
#if defined(QUIXOTE_PAGE_FRAGMENT_LAYOUT)
          ready = fragments ? input.PrepareFragments(8) : input.Prepare();
#else
          CHECK(!fragments);
          ready = input.Prepare();
#endif
          if (ready) break;
          auto bytes = input.read_buffer();
          const auto got = reader.ReadAvailable(input.read_offset(), bytes);
          if (got) input.AdvanceRead(got);
          if (input.pending()) {
            bytes = input.read_buffer();
            reader.Read(input.read_offset(), bytes);
            input.AdvanceRead(bytes.size());
          }
        }
        // Release all borrowed page spans before preparing the next page,
        // matching the scalar reader's opportunity to reuse exclusive storage.
        const auto page = input.Take();
        CHECK(page.type == 0 || page.type == 3);
        CHECK(page.encoding == 0 && page.num_values > 0);
        CHECK(page.definition_bytes == 0 && page.repetition_bytes == 0);
        const Buffer* tail = &page.data;
        std::size_t bytes = page.data.size();
#if defined(QUIXOTE_PAGE_FRAGMENT_LAYOUT)
        bytes += page.continuation.size();
        if (page.continuation.size()) tail = &page.continuation;
#endif
        CHECK(bytes == uint64_t(page.num_values) * 8);
        CHECK(rows + page.num_values <= group.rows);
        counts.checksum += Word(page.data.data()) + Word(tail->data() + tail->size() - 8);
        counts.pages += 1;
        counts.payload_bytes += bytes;
        counts.rows += page.num_values;
        if (validate) {
          uint64_t position = group.ordinal + rows;
          auto values = [&](const Buffer& data) {
            CHECK(data.size() % 8 == 0);
            for (std::size_t offset = 0; offset < data.size(); offset += 8, ++position) {
              const auto x = position % 1024;
              CHECK(Word(data.data() + offset) == (column == 0 ? x : 2 * x + 1));
            }
          };
          values(page.data);
#if defined(QUIXOTE_PAGE_FRAGMENT_LAYOUT)
          values(page.continuation);
#endif
          CHECK(position == group.ordinal + rows + page.num_values);
        }
        rows += page.num_values;
      }
    }
  }
}
}

int main(int argc, char** argv) {
  try {
    CHECK(argc == 6);
    const std::string mode = argv[2], action = argv[5];
    CHECK(mode == "contiguous" || mode == "fragments");
    const bool fragments = mode == "fragments";
#if !defined(QUIXOTE_PAGE_FRAGMENT_LAYOUT)
    CHECK(!fragments);
#endif
    const auto iterations = std::stoull(argv[3]), workers = std::stoull(argv[4]);
    CHECK(iterations > 0 && (workers == 1 || workers == 4) && iterations % workers == 0);
    CHECK(action == "check" || action == "bench");
    Descriptor file(argv[1]);
    Counts setup;
    Reader metadata_reader(file, setup);
    const auto metadata = ReadMetadata(metadata_reader, std::vector<std::string>{"x", "y"});
    CHECK(metadata.groups.size() == 32 && metadata.schema.fields.size() == 2);
    for (std::size_t c = 0; c < 2; ++c) {
      CHECK(metadata.schema.fields[c].type == Type::Int64 && !metadata.schema.fields[c].nullable);
      CHECK(metadata.encodings[c].bytes == 8 && !metadata.encodings[c].big_endian);
    }
    auto ledger = std::make_shared<MemoryLedger>();
    auto budget = std::make_shared<QueryBudget>(ledger, 64 << 20);
    Counts validation;
    Scan(file, metadata, budget, fragments, true, validation);
    CHECK(validation.rows == 8388608 && validation.pages == 448);
    CHECK(validation.payload_bytes == 67108864);
    CHECK(ledger->stats().working_live_bytes == 0);
#if defined(QUIXOTE_PAGE_OBSERVER)
    ResetPageAllocations();
#endif
    std::vector<Counts> counts(workers);
    std::vector<std::thread> threads;
    std::barrier start(static_cast<std::ptrdiff_t>(workers + 1));
    std::exception_ptr error;
    std::mutex error_mutex;
    for (std::size_t worker = 0; worker < workers; ++worker) threads.emplace_back([&, worker] {
      start.arrive_and_wait();
      try {
        for (uint64_t i = worker; i < iterations; i += workers)
          Scan(file, metadata, budget, fragments, action == "check", counts[worker]);
      } catch (...) {
        std::lock_guard lock(error_mutex);
        if (!error) error = std::current_exception();
      }
    });
    const auto cpu_start = std::clock();
    const auto wall_start = std::chrono::steady_clock::now();
    start.arrive_and_wait();
    for (auto& thread : threads) thread.join();
    const auto wall_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - wall_start).count();
    const auto cpu_s = double(std::clock() - cpu_start) / CLOCKS_PER_SEC;
    if (error) std::rethrow_exception(error);
    Counts total;
    for (const auto& c : counts) {
      total.calls += c.calls; total.available_calls += c.available_calls;
      total.fallback_calls += c.fallback_calls; total.read_bytes += c.read_bytes;
      total.pages += c.pages; total.payload_bytes += c.payload_bytes;
      total.rows += c.rows; total.checksum += c.checksum;
    }
    CHECK(total.pages == validation.pages * iterations && total.rows == validation.rows * iterations);
    CHECK(total.payload_bytes == validation.payload_bytes * iterations);
    CHECK(total.checksum == validation.checksum * iterations);
    CHECK(ledger->stats().working_live_bytes == 0 && ledger->stats().held_bytes == 0);
    budget->Close();
    std::cout << std::setprecision(17) << "{\"validated\":true,\"mode\":\"" << mode
      << "\",\"cpu_threads\":" << workers << ",\"iterations\":" << iterations
      << ",\"long_elapsed_s\":" << wall_s << ",\"cpu_s\":" << cpu_s
      << ",\"pages\":" << total.pages << ",\"rows\":" << total.rows
      << ",\"payload_bytes\":" << total.payload_bytes << ",\"read_calls\":" << total.calls
      << ",\"available_calls\":" << total.available_calls << ",\"fallback_calls\":" << total.fallback_calls
      << ",\"read_bytes\":" << total.read_bytes << ",\"checksum\":" << total.checksum
      << ",\"working_bytes\":0,\"held_bytes\":0";
#if defined(QUIXOTE_PAGE_OBSERVER)
    const auto a = PageAllocations();
    CHECK(a.live_bytes == 0);
    std::cout << ",\"observed\":true,\"allocations\":" << a.allocations
      << ",\"allocated_bytes\":" << a.allocated_bytes << ",\"peak_payload_bytes\":" << a.peak_bytes
      << ",\"live_payload_bytes\":" << a.live_bytes;
#else
    std::cout << ",\"observed\":false";
#endif
    std::cout << "}\n";
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
