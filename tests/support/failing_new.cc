// SPDX-License-Identifier: Apache-2.0
#include "failing_new.h"
#include <cstdlib>
#include <new>

namespace {
thread_local int remaining = -1;
thread_local int failures = 0;
void CheckAllocation() {
  if (remaining == 0) { ++failures; throw std::bad_alloc(); }
  if (remaining > 0) --remaining;
}
}
void FailNewAfter(int count) noexcept { remaining = count; }
int FailedNewCount() noexcept { return failures; }
void* operator new(std::size_t size) {
  CheckAllocation();
  if (auto* ptr = std::malloc(size ? size : 1)) return ptr;
  throw std::bad_alloc();
}
void* operator new[](std::size_t size) { return ::operator new(size); }
void* operator new(std::size_t size, std::align_val_t alignment) {
  CheckAllocation();
  void* ptr = nullptr;
  // PMR byte/bitmap containers can request alignment 1. posix_memalign also
  // requires a multiple of sizeof(void*); rounding up still meets the request.
  const auto requested = static_cast<std::size_t>(alignment);
  const auto actual = requested < sizeof(void*) ? sizeof(void*) : requested;
  if (posix_memalign(&ptr, actual, size ? size : 1) == 0) return ptr;
  throw std::bad_alloc();
}
void* operator new[](std::size_t size, std::align_val_t alignment) { return ::operator new(size, alignment); }
// The nothrow forms must come from this allocator too: the replaced deletes below free
// every pointer with std::free (std::stable_partition, for example, uses nothrow new).
void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
  try { return ::operator new(size); } catch (...) { return nullptr; }
}
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
  try { return ::operator new(size); } catch (...) { return nullptr; }
}
void* operator new(std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept {
  try { return ::operator new(size, alignment); } catch (...) { return nullptr; }
}
void* operator new[](std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept {
  try { return ::operator new(size, alignment); } catch (...) { return nullptr; }
}
void operator delete(void* ptr, const std::nothrow_t&) noexcept { std::free(ptr); }
void operator delete[](void* ptr, const std::nothrow_t&) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::align_val_t, const std::nothrow_t&) noexcept { std::free(ptr); }
void operator delete[](void* ptr, std::align_val_t, const std::nothrow_t&) noexcept { std::free(ptr); }
void operator delete(void* ptr) noexcept { std::free(ptr); }
void operator delete[](void* ptr) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::size_t) noexcept { std::free(ptr); }
void operator delete[](void* ptr, std::size_t) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::align_val_t) noexcept { std::free(ptr); }
void operator delete[](void* ptr, std::align_val_t) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::size_t, std::align_val_t) noexcept { std::free(ptr); }
void operator delete[](void* ptr, std::size_t, std::align_val_t) noexcept { std::free(ptr); }
