// SPDX-License-Identifier: MIT
#include "file_snapshot.h"
#include <array>
#include <iostream>

namespace rc = quixote_read_copy;
void Check(bool value, const char* message) {
  if (!value) throw std::runtime_error(message);
}

int main(int argc, char** argv) {
  if (argc != 2) return 2;
  const int fd = ::open(argv[1], O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
  if (fd < 0) return 2;
  try {
    Check(::write(fd, "abcdefghij", 10) == 10, "fixture write");
    struct stat info;
    Check(::fstat(fd, &info) == 0, "fixture stat");
    const auto* snapshot = rc::Find(argv[1], fd, info);
    Check(snapshot && snapshot->size() == 10, "target snapshot missing");
    Check(snapshot->copy == (std::string(std::getenv("QUIXOTE_READ_COPY_MODE")) == "copy"),
          "mode mismatch");
    Check(rc::Find(argv[1], fd, info) == snapshot, "snapshot not shared");
    Check(rc::Find("another-file", fd, info) == nullptr, "non-target intercepted");
    std::array<std::byte, 4> bytes;
    snapshot->Read(2, bytes);
    Check(std::memcmp(bytes.data(), "cdef", 4) == 0, "snapshot range");
    Check(::pwrite(fd, "ZZZZ", 4, 2) == 4, "source overwrite");
    snapshot->Read(2, bytes);
    Check(std::memcmp(bytes.data(), "cdef", 4) == 0, "snapshot aliases mutable file");
    snapshot->Read(10, {});
    for (const int64_t offset : {-1, 8, 11}) {
      bool rejected = false;
      try { snapshot->Read(offset, bytes); }
      catch (const std::out_of_range&) { rejected = true; }
      Check(rejected, "out-of-range read accepted");
    }
    auto changed = info;
    ++changed.st_ino;
    bool rejected = false;
    try { rc::Find(argv[1], fd, changed); }
    catch (const std::runtime_error&) { rejected = true; }
    Check(rejected, "replacement fixture accepted");
    ::close(fd);
    std::cout << "snapshot bytes, mode, identity and ranges verified\n";
    return 0;
  } catch (const std::exception& error) {
    ::close(fd);
    std::cerr << error.what() << '\n';
    return 1;
  }
}
