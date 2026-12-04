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
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <string>
#include <string_view>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace {
struct CopyResult { int status; std::size_t bytes; };

[[gnu::noinline]] CopyResult Copy(int fd, const std::byte* source, std::size_t offset,
                                std::byte* destination, std::size_t bytes) {
#if defined(QUIXOTE_COPY_pread)
  std::size_t done = 0;
  while (done != bytes) {
    const auto got = ::pread(fd, destination + done, bytes - done, offset + done);
    if (got < 0) { if (errno == EINTR) continue; return {errno, done}; }
    if (!got) return {EIO, done};
    done += got;
  }
  return {0, done};
#elif defined(QUIXOTE_COPY_mach)
  mach_vm_size_t copied = 0;
  const auto status = mach_vm_read_overwrite(mach_task_self(),
      reinterpret_cast<mach_vm_address_t>(source + offset), bytes,
      reinterpret_cast<mach_vm_address_t>(destination), &copied);
  if (status != KERN_SUCCESS) return {status, 0};
  if (copied != bytes) return {EIO, copied};
  // A mapped final page may remain readable beyond the file's current EOF.
  struct stat info;
  if (fstat(fd, &info) < 0) return {errno, copied};
  if (info.st_size < 0 || offset > uint64_t(info.st_size) ||
      bytes > uint64_t(info.st_size) - offset) return {EIO, copied};
  return {0, copied};
#else
  std::memcpy(destination, source + offset, bytes);
  return {0, bytes};
#endif
}

uint64_t Consume(const std::byte* data, std::size_t bytes) {
  uint64_t sum = 0;
  std::size_t pos = 0;
  for (; bytes - pos >= 8; pos += 8) {
    uint64_t word;
    std::memcpy(&word, data + pos, 8);
    sum += word;
  }
  for (; pos < bytes; ++pos) sum += uint8_t(data[pos]);
  return sum;
}

struct Fixture {
  Fixture(const std::string& directory, std::size_t bytes, std::size_t offset,
          std::size_t ranges) {
    const auto page = std::size_t(sysconf(_SC_PAGESIZE));
    stride = ((bytes + offset + page - 1) / page) * page;
    extent = ranges * stride + page;
    auto path = directory + "/guarded-copy-XXXXXX";
    fd = mkstemp(path.data());
    CHECK(fd >= 0);
    CHECK(unlink(path.c_str()) == 0);
    std::vector<std::byte> input(extent, std::byte{0x5b});
    for (std::size_t range = 1; range < ranges; range += 2)
      std::fill(input.begin() + range * stride, input.begin() + (range + 1) * stride,
                std::byte{0x6d});
    CHECK(write(fd, input.data(), input.size()) == ssize_t(input.size()));
    source = static_cast<const std::byte*>(mmap(nullptr, extent, PROT_READ, MAP_SHARED, fd, 0));
    CHECK(source != MAP_FAILED);
    output_extent = stride + 3 * page;
    output = static_cast<std::byte*>(mmap(nullptr, output_extent, PROT_READ | PROT_WRITE,
                                        MAP_PRIVATE | MAP_ANON, -1, 0));
    CHECK(output != MAP_FAILED);
    std::memset(output, 0xa5, output_extent);
    data = output + page + (offset ? 5 : 0);
  }
  ~Fixture() {
    if (source) munmap(const_cast<std::byte*>(source), extent);
    munmap(output, output_extent);
    if (fd >= 0) close(fd);
  }
  void DropInput() {
    CHECK(munmap(const_cast<std::byte*>(source), extent) == 0);
    source = nullptr;
    CHECK(close(fd) == 0);
    fd = -1;
  }
  int fd;
  const std::byte* source;
  std::byte *output, *data;
  std::size_t extent, output_extent, stride;
};
}

int main(int argc, char** argv) {
  CHECK(argc == 6);
  const std::string_view scenario(argv[2]);
  CHECK(scenario == "valid" || scenario == "truncated" || scenario == "remapped-truncated" || scenario == "partial" ||
        scenario == "retained-write" || scenario == "retained-truncate" ||
        scenario == "changed-before" || scenario == "changed-after-first" ||
        scenario == "bench" || scenario == "bench-rotate");
  const auto bytes = std::stoull(argv[3]), offset = std::stoull(argv[4]);
  const auto iterations = std::stoull(argv[5]);
  CHECK(bytes && bytes <= (1U << 20) && (offset == 0 || offset == 3));
  CHECK(iterations && iterations <= 1000000);
  const auto ranges = scenario == "bench-rotate" ? 64U : 1U;
  Fixture file(argv[1], bytes, offset, ranges);
  if (scenario == "changed-before") {
    std::vector<std::byte> replacement(file.extent, std::byte{0x6d});
    CHECK(pwrite(file.fd, replacement.data(), replacement.size(), 0) == ssize_t(replacement.size()));
  }
  if (scenario == "truncated") CHECK(ftruncate(file.fd, 0) == 0);
  if (scenario == "remapped-truncated") {
    CHECK(ftruncate(file.fd, 0) == 0);
    CHECK(munmap(const_cast<std::byte*>(file.source), file.extent) == 0);
    file.source = static_cast<const std::byte*>(mmap(nullptr, file.extent, PROT_READ,
                                                    MAP_SHARED, file.fd, 0));
    CHECK(file.source != MAP_FAILED);
  }
  if (scenario == "partial") CHECK(ftruncate(file.fd, offset + bytes / 2) == 0);
  const auto first = Copy(file.fd, file.source, offset, file.data, bytes);
  if (scenario == "truncated" || scenario == "remapped-truncated" || scenario == "partial") {
    CHECK(first.status != 0);
    std::cout << "{\"validated\":true,\"scenario\":\"" << scenario
              << "\",\"status\":" << first.status << ",\"copied\":" << first.bytes << "}\n";
    return 0;
  }
  CHECK(first.status == 0 && first.bytes == bytes);
  if (scenario == "changed-after-first") {
    std::vector<std::byte> replacement(file.extent, std::byte{0x6d});
    CHECK(pwrite(file.fd, replacement.data(), replacement.size(), 0) == ssize_t(replacement.size()));
    std::vector<std::byte> next(bytes + 2, std::byte{0xa5});
    const auto second = Copy(file.fd, file.source, offset, next.data() + 1, bytes);
    CHECK(second.status == 0 && second.bytes == bytes);
    file.DropInput();
    CHECK(std::all_of(next.begin() + 1, next.end() - 1,
                      [](auto byte) { return byte == std::byte{0x6d}; }));
    CHECK(next.front() == std::byte{0xa5} && next.back() == std::byte{0xa5});
  }
  if (scenario == "retained-write") {
    std::vector<std::byte> replacement(file.extent, std::byte{0x6d});
    CHECK(pwrite(file.fd, replacement.data(), replacement.size(), 0) == ssize_t(replacement.size()));
    file.DropInput();
  }
  if (scenario == "retained-truncate") {
    CHECK(ftruncate(file.fd, 0) == 0);
    file.DropInput();
  }
  const auto expected_byte = scenario == "changed-before" ? std::byte{0x6d} : std::byte{0x5b};
  CHECK(std::all_of(file.data, file.data + bytes, [expected_byte](auto byte) { return byte == expected_byte; }));
  CHECK(file.data[-1] == std::byte{0xa5} && file.data[bytes] == std::byte{0xa5});
  const auto word = 0x0101010101010101ULL * uint8_t(expected_byte);
  const auto expected = word * (bytes / 8) + uint64_t(uint8_t(expected_byte)) * (bytes % 8);
  CHECK(Consume(file.data, bytes) == expected);
  const auto alternate = 0x6d6d6d6d6d6d6d6dULL * (bytes / 8) + uint64_t{0x6d} * (bytes % 8);
  if (ranges > 1) {
    for (uint64_t range = 0; range < ranges; ++range) {
      const auto copied = Copy(file.fd, file.source, offset + range * file.stride,
                               file.data, bytes);
      CHECK(copied.status == 0 && copied.bytes == bytes);
      CHECK(Consume(file.data, bytes) == (range % 2 ? alternate : expected));
    }
  }
  uint64_t checksum = 0;
  const auto cpu_start = std::clock();
  const auto start = std::chrono::steady_clock::now();
  if (scenario == "bench" || scenario == "bench-rotate") {
    for (uint64_t i = 0; i < iterations; ++i) {
      const auto copied = Copy(file.fd, file.source, offset + (i % ranges) * file.stride,
                               file.data, bytes);
      CHECK(copied.status == 0 && copied.bytes == bytes);
      // Keep every copied buffer observable before its next overwrite.
      std::atomic_signal_fence(std::memory_order_seq_cst);
      checksum += Consume(file.data, bytes);
    }
    CHECK(checksum == (ranges == 1 ? iterations * expected :
        ((iterations + 1) / 2) * expected + (iterations / 2) * alternate));
  }
  const auto wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  const auto cpu = double(std::clock() - cpu_start) / CLOCKS_PER_SEC;
  CHECK(file.data[-1] == std::byte{0xa5} && file.data[bytes] == std::byte{0xa5});
  std::cout << std::setprecision(12) << "{\"validated\":true,\"scenario\":\"" << scenario
            << "\",\"bytes\":" << bytes << ",\"offset\":" << offset
            << ",\"iterations\":" << iterations << ",\"ranges\":" << ranges
            << ",\"checksum\":" << checksum
            << ",\"held_bytes\":0,\"cpu_threads\":1,\"long_elapsed_s\":" << wall
            << ",\"cpu_s\":" << cpu << "}\n";
}
