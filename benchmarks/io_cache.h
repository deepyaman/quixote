// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <fcntl.h>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <system_error>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <libproc.h>
#include <sys/resource.h>
#endif

namespace probe::io_cache {
inline constexpr std::size_t kBytes = 65536;

class File {
 public:
  explicit File(std::string path, bool bypass = false, bool create = false)
      : path_(std::move(path)) {
    const int flags = create ? O_RDWR | O_CREAT | O_EXCL : O_RDONLY;
    fd_ = ::open(path_.c_str(), flags | O_CLOEXEC, 0600);
    if (fd_ < 0) throw std::system_error(errno, std::generic_category(), "open");
    remove_ = create;
    int error = 0;
    if (bypass) {
#if defined(__linux__)
      const int current = ::fcntl(fd_, F_GETFL);
      if (current < 0 || ::fcntl(fd_, F_SETFL, current | O_DIRECT) != 0) error = errno;
#elif defined(__APPLE__)
      if (::fcntl(fd_, F_NOCACHE, 1) != 0) error = errno;
#else
#error "The cache controls support Linux and macOS"
#endif
    }
    if (error) {
      Close();
      if (remove_) ::unlink(path_.c_str());
      throw std::system_error(error, std::generic_category(), "cache policy");
    }
  }
  File(const File&) = delete;
  File& operator=(const File&) = delete;
  ~File() {
    Close();
    if (remove_) ::unlink(path_.c_str());
  }
  void Close() noexcept {
    if (fd_ >= 0) ::close(fd_);
    fd_ = -1;
  }
  off_t Size() const {
    struct stat info{};
    if (::fstat(fd_, &info) != 0)
      throw std::system_error(errno, std::generic_category(), "fstat");
    if (!S_ISREG(info.st_mode) || info.st_size < 0)
      throw std::runtime_error("cache input must be a regular file");
    return info.st_size;
  }
  const std::string& path() const noexcept { return path_; }
  void Read(std::byte* output, std::size_t bytes = kBytes, off_t offset = 0) const {
    Transfer(output, bytes, offset, false);
  }
  void Write(std::byte* input, std::size_t bytes = kBytes, off_t offset = 0) const {
    Transfer(input, bytes, offset, true);
  }
  void Truncate(off_t bytes) const {
    if (::ftruncate(fd_, bytes) != 0)
      throw std::system_error(errno, std::generic_category(), "ftruncate");
  }
  void Sync() const {
    if (::fsync(fd_) != 0) throw std::system_error(errno, std::generic_category(), "fsync");
  }
 private:
  void Transfer(std::byte* data, std::size_t bytes, off_t offset, bool write) const {
    std::size_t done = 0;
    while (done < bytes) {
      const auto got = write ? ::pwrite(fd_, data + done, bytes - done, offset + done)
                             : ::pread(fd_, data + done, bytes - done, offset + done);
      if (got < 0) {
        if (errno == EINTR) continue;
        throw std::system_error(errno, std::generic_category(), write ? "pwrite" : "pread");
      }
      if (!got) throw std::runtime_error("zero-length file I/O");
      done += static_cast<std::size_t>(got);
    }
  }
  std::string path_;
  int fd_ = -1;
  bool remove_ = false;
};

inline auto Buffer() {
  void* data = nullptr;
  const auto page_size = ::sysconf(_SC_PAGESIZE);
  if (page_size <= 0 || kBytes % page_size)
    throw std::runtime_error("unsupported VM page size");
  const int error = ::posix_memalign(&data, page_size, kBytes);
  if (error) throw std::system_error(error, std::generic_category(), "read buffer");
  return std::unique_ptr<std::byte, decltype(&std::free)>(
      static_cast<std::byte*>(data), &std::free);
}

// Do not inspect the destination before timing: F_NOCACHE cannot evict hot pages.
class ColdCopy {
 public:
  ColdCopy(const std::string& source, const std::string& destination)
      : file_(destination, true, true) {
    File input(source);
    bytes_ = input.Size();
    auto buffer = Buffer();
    for (off_t offset = 0; offset < bytes_;) {
      const auto bytes = static_cast<std::size_t>(std::min<off_t>(kBytes, bytes_ - offset));
      input.Read(buffer.get(), bytes, offset);
      std::fill(buffer.get() + bytes, buffer.get() + kBytes, std::byte{0});
      file_.Write(buffer.get(), kBytes, offset);
      offset += bytes;
    }
    file_.Truncate(bytes_);
    file_.Sync();
    file_.Close();
  }
  uint64_t bytes() const noexcept { return bytes_; }
  const std::string& path() const noexcept { return file_.path(); }
 private:
  File file_;
  off_t bytes_ = 0;
};

inline uint64_t StorageReadBytes() {
#if defined(__linux__)
  std::ifstream input("/proc/self/io");
  std::string name;
  uint64_t value;
  while (input >> name >> value)
    if (name == "read_bytes:") return value;
  throw std::runtime_error("process storage-read counter is unavailable");
#elif defined(__APPLE__)
  rusage_info_v4 info{};
  if (::proc_pid_rusage(::getpid(), RUSAGE_INFO_V4,
                       reinterpret_cast<rusage_info_t*>(&info)) != 0)
    throw std::system_error(errno, std::generic_category(), "proc_pid_rusage");
  return info.ri_diskio_bytesread;
#endif
}
}  // namespace probe::io_cache
