// SPDX-License-Identifier: MIT
#pragma once
#include <cstdint>
#ifdef __APPLE__
#include <pthread.h>
#else
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace quixote::detail {
inline uint64_t NativeThreadID() noexcept {
  thread_local const uint64_t id = [] {
#ifdef __APPLE__
    uint64_t value = 0;
    pthread_threadid_np(nullptr, &value);
    return value;
#else
    return uint64_t(syscall(SYS_gettid));
#endif
  }();
  return id;
}
}  // namespace quixote::detail
