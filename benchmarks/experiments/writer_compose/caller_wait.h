// SPDX-License-Identifier: MIT
#pragma once
#include "native_thread_id.h"
#include <cerrno>
#include <charconv>
#include <cctype>
#include <cstdint>
#include <fcntl.h>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <time.h>
#include <unistd.h>

namespace quixote::benchmarks::caller_wait {
struct Counters { uint64_t running, queue, slices; };
inline Counters Parse(std::string_view text) {
  uint64_t fields[3];
  const auto space = [&] {
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front())))
      text.remove_prefix(1);
  };
  for (auto& field : fields) {
    space();
    if (text.empty() || text.front() < '0' || text.front() > '9')
      throw std::runtime_error("invalid schedstat counter");
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), field);
    if (error != std::errc{} || (end != text.data() + text.size() &&
        !std::isspace(static_cast<unsigned char>(*end))))
      throw std::runtime_error("invalid schedstat counter");
    text.remove_prefix(end - text.data());
  }
  space();
  if (!text.empty()) throw std::runtime_error("extra schedstat fields");
  return {fields[0], fields[1], fields[2]};
}
inline uint64_t ThreadCPU() {
  timespec value{};
  if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &value))
    throw std::system_error(errno, std::generic_category(), "caller CPU clock");
  return uint64_t(value.tv_sec) * 1000000000 + value.tv_nsec;
}
// Open and read on the caller thread; /proc/thread-self is resolved at open.
class Reader {
 public:
  Reader() : fd_(open("/proc/thread-self/schedstat", O_RDONLY | O_CLOEXEC)),
             tid_(detail::NativeThreadID()) {
    if (fd_ < 0) throw std::system_error(errno, std::generic_category(), "open schedstat");
  }
  ~Reader() { close(fd_); }
  Reader(const Reader&) = delete;
  Reader& operator=(const Reader&) = delete;
  uint64_t tid() const { return tid_; }
  Counters Read() const {
    char buffer[128];
    ssize_t size;
    do { size = pread(fd_, buffer, sizeof(buffer), 0); } while (size < 0 && errno == EINTR);
    if (size < 0) throw std::system_error(errno, std::generic_category(), "read schedstat");
    if (!size || size == sizeof(buffer)) throw std::runtime_error("truncated schedstat");
    return Parse({buffer, size_t(size)});
  }
 private:
  int fd_;
  uint64_t tid_;
};
}  // namespace quixote::benchmarks::caller_wait
