// SPDX-License-Identifier: MIT
#pragma once
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <span>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace quixote_read_copy {
// Diagnostic storage outside query accounting, identical in both enabled modes.
class Snapshot {
 public:
  Snapshot(int fd, const struct stat& info, bool copy_mode)
      : copy(copy_mode), identity(info), bytes_(info.st_size) {
    std::size_t offset = 0;
    while (offset < bytes_.size()) {
      const auto got = ::pread(fd, bytes_.data() + offset, bytes_.size() - offset, offset);
      if (got < 0) {
        if (errno == EINTR) continue;
        throw std::system_error(errno, std::generic_category(), "snapshot read");
      }
      if (!got) throw std::runtime_error("snapshot source truncated");
      offset += got;
    }
  }
  std::size_t size() const { return bytes_.size(); }
  void Read(int64_t offset, std::span<std::byte> output) const {
    if (offset < 0 || uint64_t(offset) > bytes_.size() ||
        output.size() > bytes_.size() - uint64_t(offset))
      throw std::out_of_range("snapshot read outside file");
    if (!output.empty()) std::memcpy(output.data(), bytes_.data() + offset, output.size());
  }
  const bool copy;
  const struct stat identity;
 private:
  std::vector<std::byte> bytes_;
};

inline const Snapshot* Find(std::string_view path, int fd, const struct stat& info) {
  const auto* mode = std::getenv("QUIXOTE_READ_COPY_MODE");
  if (!mode) return nullptr;
  if (std::string_view(mode) != "pread" && std::string_view(mode) != "copy")
    throw std::invalid_argument("snapshot mode must be pread or copy");
  const auto* target = std::getenv("QUIXOTE_READ_COPY_PATH");
  if (!target) throw std::invalid_argument("snapshot fixture path is required");
  if (path != target) return nullptr;
  static const Snapshot snapshot(fd, info, std::string_view(mode) == "copy");
  if (snapshot.identity.st_dev != info.st_dev || snapshot.identity.st_ino != info.st_ino ||
      snapshot.identity.st_size != info.st_size)
    throw std::runtime_error("snapshot fixture identity changed");
  return &snapshot;
}
}  // namespace quixote_read_copy
