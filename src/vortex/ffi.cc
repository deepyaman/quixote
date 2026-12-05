// SPDX-License-Identifier: MIT
#include "vortex/ffi.h"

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

SessionHandle NewSession() {
  SessionHandle session(vx_session_new());
  if (!session) throw EngineError(ErrorCode::ResourceLimit, "failed to create a Vortex session");
  return session;
}
}  // namespace quixote::detail::vortex
