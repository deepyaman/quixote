// SPDX-License-Identifier: MIT
#include "vortex/ffi.h"

#include <filesystem>
#include <mutex>
#include <optional>
#include <vector>
#include <sys/stat.h>
#include <unordered_map>

namespace quixote::detail::vortex {
ErrorSlot::~ErrorSlot() {
  if (error_) vx_error_free(error_);
}

vx_error** ErrorSlot::out() noexcept {
  if (error_) vx_error_free(std::exchange(error_, nullptr));
  return &error_;
}

void ErrorSlot::Check(std::string_view operation, ErrorCode code) {
  if (!error_) return;
  vx_error* error = std::exchange(error_, nullptr);
  const bool panic = vx_error_get_code(error) == VX_ERROR_CODE_PANIC;
  std::string message(operation);
  message += panic ? ": Vortex panicked: " : ": ";
  message += View(vx_error_message(error));
  vx_error_free(error);
  throw EngineError(panic ? ErrorCode::Internal : code, std::move(message));
}

namespace {
struct FileIdentity {
  dev_t device;
  ino_t inode;
  off_t size;
  int64_t modified_ns;
  bool operator==(const FileIdentity&) const = default;
};

std::optional<FileIdentity> Identify(const std::string& path) {
  struct stat info;
  if (::stat(path.c_str(), &info) != 0) return std::nullopt;
#if defined(__APPLE__)
  const auto& modified = info.st_mtimespec;
#else
  const auto& modified = info.st_mtim;
#endif
  return FileIdentity{info.st_dev, info.st_ino, info.st_size,
                      int64_t(modified.tv_sec) * 1000000000 + modified.tv_nsec};
}
}  // namespace

std::shared_ptr<const SessionHandle> SharedSession(std::span<const std::string> paths) {
  // Never destroyed: freeing a Vortex session during process exit would run
  // Rust teardown after other static state is gone.
  struct State {
    std::mutex mutex;
    std::shared_ptr<const SessionHandle> current;
    std::unordered_map<std::string, FileIdentity> seen;
  };
  static State* const state = new State;
  auto& [mutex, current, seen] = *state;
  std::vector<std::pair<std::string, FileIdentity>> identities;
  for (const auto& path : paths)
    if (auto identity = Identify(path)) identities.emplace_back(path, *identity);
  std::lock_guard lock(mutex);
  bool replaced = false;
  for (const auto& [path, identity] : identities) {
    const auto it = seen.find(path);
    replaced |= it != seen.end() && !(it->second == identity);
  }
  if (!current || replaced) {
    current = std::make_shared<const SessionHandle>(NewSession());
    seen.clear();
  }
  for (auto& [path, identity] : identities) seen.insert_or_assign(std::move(path), identity);
  return current;
}

std::string LiteralPath(const std::string& path) {
  if (path.find_first_of("*?[]{}") != std::string::npos)
    throw EngineError(ErrorCode::NotImplemented,
                      "Vortex paths with glob characters (*?[]{}) are not supported: '" + path + "'");
  std::error_code error;
  auto absolute = std::filesystem::absolute(path, error);
  if (error) throw EngineError(ErrorCode::IO, "resolve Vortex path '" + path + "': " + error.message());
  return absolute.lexically_normal().string();
}

SessionHandle NewSession() {
  SessionHandle session(vx_session_new());
  if (!session) throw EngineError(ErrorCode::ResourceLimit, "failed to create a Vortex session");
  return session;
}
}  // namespace quixote::detail::vortex
