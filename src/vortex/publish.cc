// SPDX-License-Identifier: MIT
// POSIX publication with the same rules as the Parquet writer: rename replaces
// an existing file, while link fails if another writer created the target.
#include "vortex/publish.h"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "quixote/error.h"

namespace quixote::detail::vortex {
namespace {
[[noreturn]] void Fail(const std::string& what, const std::string& path) {
  throw EngineError(ErrorCode::IO, what + " '" + path + "': " + std::strerror(errno));
}
}  // namespace

TemporaryPath::TemporaryPath(const std::string& target, bool overwrite)
    : target_(target), overwrite_(overwrite) {
  if (target_.empty() || target_.find('\0') != std::string::npos)
    throw EngineError(ErrorCode::Invalid, "invalid Vortex output path");
  struct stat info;
  if (!overwrite_ && ::stat(target_.c_str(), &info) == 0)
    throw EngineError(ErrorCode::IO, "Vortex output already exists: '" + target_ + "'");
  std::string name = target_ + ".quixote-XXXXXX";
  const int fd = ::mkstemp(name.data());
  if (fd < 0) Fail("create Vortex temporary file for", target_);
  ::close(fd);
  temporary_ = std::move(name);
}

TemporaryPath::~TemporaryPath() {
  if (!temporary_.empty()) ::unlink(temporary_.c_str());
}

void TemporaryPath::Publish() {
  if (temporary_.empty()) throw EngineError(ErrorCode::Internal, "Vortex output is already published");
  if (overwrite_) {
    if (::rename(temporary_.c_str(), target_.c_str())) Fail("publish Vortex file", target_);
  } else {
    if (::link(temporary_.c_str(), target_.c_str())) Fail("publish Vortex file", target_);
    if (::unlink(temporary_.c_str())) Fail("remove Vortex temporary file for", target_);
  }
  temporary_.clear();
}
}  // namespace quixote::detail::vortex
