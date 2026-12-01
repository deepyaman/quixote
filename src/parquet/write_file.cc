// SPDX-License-Identifier: Apache-2.0
#include "profile.h"
#include "write_file.h"
#include "quixote/error.h"
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>

namespace quixote::detail::parquet_write {
namespace {
[[noreturn]] void IOError(const char* action) {
  const int error = errno;
  throw EngineError(ErrorCode::IO, std::string(action) + ": " + std::strerror(error));
}
class LocalWriteFile final : public WriteFile {
 public:
  LocalWriteFile(std::string path, bool overwrite) : path_(std::move(path)), overwrite_(overwrite) {
    if (path_.empty() || path_.find('\0') != std::string::npos)
      throw EngineError(ErrorCode::Invalid, "invalid Parquet output path");
  }
  ~LocalWriteFile() override {
    if (fd_ >= 0) ::close(fd_);
    if (!temporary_.empty()) ::unlink(temporary_.c_str());
  }
  void Write(std::span<const std::byte> bytes) override {
    ProfileScope io(ProfileScope::Current(), "ParquetWrite.IO", ProfilePhase::Write);
    Open();
    while (!bytes.empty()) {
      CheckCancelled();
      const auto written = ::write(fd_, bytes.data(), bytes.size());
      if (written < 0) { if (errno == EINTR) continue; IOError("write Parquet file"); }
      if (!written) throw EngineError(ErrorCode::IO, "Parquet write made no progress");
      io.bytes += written;
      bytes = bytes.subspan(written);
    }
    CheckCancelled();
  }
  void Finish() override {
    Open();
    finished_ = true;
    const auto fd = fd_; fd_ = -1;
    if (::close(fd)) IOError("close Parquet file");
    CheckCancelled();
    if (overwrite_) {
      if (::rename(temporary_.c_str(), path_.c_str())) IOError("publish Parquet file");
    } else {
      if (::link(temporary_.c_str(), path_.c_str())) IOError("publish Parquet file");
      if (::unlink(temporary_.c_str())) IOError("remove Parquet temporary file");
    }
    temporary_.clear();
  }
  void RequestCancel() noexcept override { cancelled_ = true; }
 private:
  void CheckCancelled() {
    if (cancelled_) throw EngineError(ErrorCode::Cancelled, "Parquet write cancelled");
  }
  void Open() {
    CheckCancelled();
    if (finished_) throw EngineError(ErrorCode::Internal, "Parquet output is already finished");
    if (fd_ >= 0) return;
    temporary_ = path_ + ".quixote-XXXXXX";
    fd_ = ::mkstemp(temporary_.data());
    if (fd_ < 0) { temporary_.clear(); IOError("create Parquet temporary file"); }
    if (::fcntl(fd_, F_SETFD, FD_CLOEXEC) < 0) IOError("configure Parquet output descriptor");
  }
  std::string path_, temporary_;
  bool overwrite_, finished_ = false;
  int fd_ = -1;
  std::atomic<bool> cancelled_{false};
};
}
void IndexSpool::Append(std::span<const std::byte> bytes) {
  if (!file_) {
    file_.reset(std::tmpfile());
    if (!file_) IOError("create Parquet index spool");
    std::setbuf(file_.get(), nullptr);
  }
  if (std::fwrite(bytes.data(), 1, bytes.size(), file_.get()) != bytes.size())
    IOError("write Parquet index spool");
}

void IndexSpool::CopyTo(WriteFile& out) {
  if (!file_) return;
  if (std::fseek(file_.get(), 0, SEEK_SET)) IOError("rewind Parquet index spool");
  std::array<std::byte, 8192> buffer;
  while (auto n = std::fread(buffer.data(), 1, buffer.size(), file_.get()))
    out.Write(std::span(buffer).first(n));
  if (std::ferror(file_.get())) IOError("read Parquet index spool");
  file_.reset();
}
std::shared_ptr<WriteFile> OpenWriteFile(const std::string& path, bool overwrite) {
  return std::make_shared<LocalWriteFile>(path, overwrite);
}
}  // namespace quixote::detail::parquet_write
