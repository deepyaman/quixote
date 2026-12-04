// SPDX-License-Identifier: MIT
// Capability probe for the proposed Linux cached-read path, not a speed test.
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <linux/io_uring.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

int main(int argc, char** argv) {
  if (argc != 2) return 2;
  const int fd = ::open(argv[1], O_RDONLY | O_CLOEXEC);
  if (fd < 0) { std::perror("open"); return 1; }
  alignas(64) std::array<std::byte, 176407> expected{}, actual{};
  constexpr std::size_t sizes[]{16384, 160023, 176407};
  bool valid = true;
  std::printf("{\"reads\":[");
  for (int i = 0; i < 3; ++i) {
    // Warm the same bytes with the existing blocking primitive first.
    const auto bytes = sizes[i];
    const auto ordinary = ::pread(fd, expected.data(), bytes, 4);
    if (ordinary != ssize_t(bytes)) { std::perror("pread"); ::close(fd); return 1; }
    iovec output{actual.data(), bytes};
    errno = 0;
    const auto got = ::preadv2(fd, &output, 1, 4, RWF_NOWAIT);
    const auto error = got < 0 ? errno : 0;
    const bool agrees = got < 0 ||
        (got <= ssize_t(bytes) && std::memcmp(actual.data(), expected.data(), got) == 0);
    valid &= agrees;
    std::printf("%s{\"requested\":%zu,\"returned\":%zd,\"errno\":%d,\"prefix_agrees\":%s}",
                i ? "," : "", bytes, got, error, agrees ? "true" : "false");
  }
  ::close(fd);
  io_uring_params parameters{};
  errno = 0;
  const auto ring = ::syscall(SYS_io_uring_setup, 2U, &parameters);
  const auto ring_error = ring < 0 ? errno : 0;
  if (ring >= 0) ::close(int(ring));
  std::printf("],\"io_uring_setup\":{\"succeeded\":%s,\"errno\":%d},\"valid\":%s}\n",
              ring >= 0 ? "true" : "false", ring_error, valid ? "true" : "false");
  return valid ? 0 : 1;
}
