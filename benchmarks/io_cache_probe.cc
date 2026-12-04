// SPDX-License-Identifier: MIT
#include "io_cache.h"
#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <system_error>
#include <unistd.h>
#if defined(__APPLE__)
#include <libproc.h>
#include <sys/resource.h>
#endif

namespace {
using namespace probe::io_cache;

struct Sample {
  uint64_t storage_read_bytes;
  int64_t wall_ns;
};

Sample Measure(const File& file, std::byte* output) {
  const auto before = StorageReadBytes();
  const auto start = std::chrono::steady_clock::now();
  file.Read(output);
  const auto stop = std::chrono::steady_clock::now();
  const auto after = StorageReadBytes();
  if (after < before) throw std::runtime_error("storage-read counter went backwards");
  return {after - before,
      std::chrono::duration_cast<std::chrono::nanoseconds>(stop - start).count()};
}

void Print(const Sample& value) {
  std::cout << "{\"storage_read_bytes\":" << value.storage_read_bytes
            << ",\"wall_ns\":" << value.wall_ns << '}';
}
}  // namespace

int main(int argc, char** argv) {
  try {
    if (argc != 3 || std::strcmp(argv[1], "--fixture"))
      throw std::runtime_error("usage: io_cache_probe --fixture NEW_FILE");
    auto expected = Buffer(), actual = Buffer();
    for (std::size_t i = 0; i < kBytes; ++i) expected.get()[i] = std::byte(i & 255);
    (void)StorageReadBytes();
    (void)std::chrono::steady_clock::now();
    // An uncached writer keeps the oracle from populating the input's data cache.
    File fixture(argv[2], true, true);
    fixture.Write(expected.get());
    fixture.Sync();
    fixture.Close();
    std::array<Sample, 2> unwarmed{};
    {
      File file(argv[2], true);
      for (auto& sample : unwarmed) {
        sample = Measure(file, actual.get());
        if (std::memcmp(expected.get(), actual.get(), kBytes))
          throw std::runtime_error("unwarmed read changed bytes");
      }
    }
    Sample warm{};
    {
      File file(argv[2]);
      file.Read(actual.get());
      warm = Measure(file, actual.get());
    }
    if (std::memcmp(expected.get(), actual.get(), kBytes))
      throw std::runtime_error("buffered read changed bytes");
    std::array<Sample, 2> after_warm{};
    {
      File file(argv[2], true);
      for (auto& sample : after_warm) {
        sample = Measure(file, actual.get());
        if (std::memcmp(expected.get(), actual.get(), kBytes))
          throw std::runtime_error("cache-policy read changed bytes");
      }
    }
    uint64_t checksum = 14695981039346656037ULL;
    for (std::size_t i = 0; i < kBytes; ++i)
      checksum = (checksum ^ std::to_integer<uint8_t>(actual.get()[i])) *
                 1099511628211ULL;
    const auto page_size = ::sysconf(_SC_PAGESIZE);
    if (page_size <= 0) throw std::runtime_error("invalid VM page size");
    std::cout << "{\"bytes\":" << kBytes
              << ",\"page_size\":" << page_size
              << ",\"buffer_page_offset\":" << reinterpret_cast<uintptr_t>(actual.get()) % page_size
              << ",\"same_bytes\":true,\"checksum\":\"" << checksum << "\",\"warm\":";
    Print(warm);
    std::cout << ",\"unwarmed\":[";
    Print(unwarmed[0]); std::cout << ','; Print(unwarmed[1]);
    std::cout << "],\"after_warm\":[";
    Print(after_warm[0]); std::cout << ','; Print(after_warm[1]);
    std::cout << "]}\n";
  } catch (const std::exception& error) {
    std::cerr << "io_cache_probe: " << error.what() << '\n';
    return 1;
  }
}
