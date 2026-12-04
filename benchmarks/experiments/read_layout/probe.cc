// SPDX-License-Identifier: MIT
#include "check.h"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <iomanip>
#include <iostream>
#include <string>
#include <string_view>
#include <unistd.h>
#include <vector>

namespace {
struct ReadResult { int error; std::size_t bytes; };

[[gnu::noinline]] ReadResult Read(int fd, std::byte* data, std::size_t bytes,
                                std::size_t offset) {
  std::size_t done = 0;
  while (done != bytes) {
    const auto got = pread(fd, data + done, bytes - done, offset + done);
    if (got < 0) { if (errno == EINTR) continue; return {errno, done}; }
    if (!got) return {EIO, done};
    done += got;
  }
  return {0, done};
}

uint64_t Consume(const std::byte* data, std::size_t bytes) {
  uint64_t sum = 0;
  while (bytes >= 8) {
    uint64_t word;
    std::memcpy(&word, data, 8);
    sum += word;
    data += 8;
    bytes -= 8;
  }
  while (bytes--) sum += uint8_t(*data++);
  return sum;
}

uint64_t Expected(std::size_t bytes, uint8_t value) {
  return (0x0101010101010101ULL * value) * (bytes / 8) + value * (bytes % 8);
}

struct Fixture {
  Fixture(std::string directory, std::size_t bytes, std::size_t page)
      : stride(bytes + 23), capacity(bytes + 2 * page + 64) {
    auto path = directory + "/read-layout-XXXXXX";
    fd = mkstemp(path.data());
    CHECK(fd >= 0);
    CHECK(unlink(path.c_str()) == 0);
    std::vector<std::byte> input(13 + 64 * stride, std::byte{0x11});
    for (std::size_t range = 0; range < 64; ++range) {
      const auto start = input.begin() + 13 + range * stride;
      std::fill(start, start + bytes, range % 2 ? std::byte{0x6d} : std::byte{0x5b});
    }
    std::size_t written = 0;
    while (written != input.size()) {
      const auto got = write(fd, input.data() + written, input.size() - written);
      if (got < 0 && errno == EINTR) continue;
      CHECK(got > 0);
      written += got;
    }
#if defined(QUIXOTE_LAYOUT_normal)
    CHECK(posix_memalign(&allocation, 64, capacity) == 0);
#else
    CHECK(posix_memalign(&allocation, page, capacity) == 0);
#endif
    std::memset(allocation, 0xa5, capacity);
  }
  ~Fixture() { close(fd); std::free(allocation); }
  std::byte* Destination(std::size_t offset, std::size_t page) {
    auto* base = static_cast<std::byte*>(allocation);
#if defined(QUIXOTE_LAYOUT_normal)
    return base + 64;
#elif defined(QUIXOTE_LAYOUT_page)
    return base + page;
#else
    return base + page + offset % page;
#endif
  }
  int fd;
  void* allocation = nullptr;
  std::size_t stride, capacity;
};
}

int main(int argc, char** argv) {
  CHECK(argc == 5);
  const auto bytes = std::stoull(argv[2]), iterations = std::stoull(argv[3]);
  const std::string_view mode(argv[4]);
  CHECK(bytes > 0 && bytes <= 1048576 && iterations > 0 && iterations <= 1000000);
  CHECK(mode == "check" || mode == "bench");
  const auto native_page = sysconf(_SC_PAGESIZE);
  CHECK(native_page > 0);
  const auto page = std::size_t(native_page);
  Fixture file(argv[1], bytes, page);
  const auto even = Expected(bytes, 0x5b), odd = Expected(bytes, 0x6d);
  std::size_t congruent_ranges = 0, page_aligned_ranges = 0;
  for (std::size_t range = 0; range < 64; ++range) {
    const auto offset = 13 + range * file.stride;
    auto* data = file.Destination(offset, page);
    congruent_ranges += reinterpret_cast<uintptr_t>(data) % page == offset % page;
    page_aligned_ranges += reinterpret_cast<uintptr_t>(data) % page == 0;
    data[-1] = data[bytes] = std::byte{0xa5};
    const auto read = Read(file.fd, data, bytes, offset);
    CHECK(read.error == 0 && read.bytes == bytes);
    const auto value = range % 2 ? std::byte{0x6d} : std::byte{0x5b};
    CHECK(std::all_of(data, data + bytes, [value](auto byte) { return byte == value; }));
    CHECK(Consume(data, bytes) == (range % 2 ? odd : even));
    CHECK(data[-1] == std::byte{0xa5} && data[bytes] == std::byte{0xa5});
  }
  uint64_t checksum = 0;
  const auto cpu_start = std::clock();
  const auto start = std::chrono::steady_clock::now();
  if (mode == "bench") {
    for (std::size_t i = 0; i < iterations; ++i) {
      const auto offset = 13 + (i % 64) * file.stride;
      auto* data = file.Destination(offset, page);
      data[-1] = data[bytes] = std::byte{0xa5};
      const auto read = Read(file.fd, data, bytes, offset);
      CHECK(read.error == 0 && read.bytes == bytes);
      std::atomic_signal_fence(std::memory_order_seq_cst);
      checksum += Consume(data, bytes);
      CHECK(data[-1] == std::byte{0xa5} && data[bytes] == std::byte{0xa5});
    }
    CHECK(checksum == ((iterations + 1) / 2) * even + (iterations / 2) * odd);
  }
  const auto wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  const auto cpu = double(std::clock() - cpu_start) / CLOCKS_PER_SEC;
  if (mode == "check") {
    auto* data = file.Destination(13, page);
    std::memset(data - 1, 0xa5, bytes + 2);
    CHECK(ftruncate(file.fd, 13 + bytes / 2) == 0);
    const auto partial = Read(file.fd, data, bytes, 13);
    CHECK(partial.error == EIO && partial.bytes == bytes / 2);
    CHECK(std::all_of(data, data + bytes / 2, [](auto b) { return b == std::byte{0x5b}; }));
    CHECK(std::all_of(data + bytes / 2, data + bytes + 1, [](auto b) { return b == std::byte{0xa5}; }));
    CHECK(data[-1] == std::byte{0xa5});
    CHECK(ftruncate(file.fd, 0) == 0);
    const auto empty = Read(file.fd, data, bytes, 13);
    CHECK(empty.error == EIO && empty.bytes == 0);
  }
  std::cout << std::setprecision(12) << "{\"validated\":true,\"bytes\":" << bytes
            << ",\"iterations\":" << iterations << ",\"page_size\":" << page
            << ",\"ranges\":64,\"checksum\":" << checksum
            << ",\"congruent_ranges\":" << congruent_ranges
            << ",\"page_aligned_ranges\":" << page_aligned_ranges
            << ",\"capacity_bytes\":" << file.capacity
            << ",\"held_bytes\":0,\"cpu_threads\":1,\"long_elapsed_s\":" << wall
            << ",\"cpu_s\":" << cpu << "}\n";
}
