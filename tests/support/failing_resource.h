// SPDX-License-Identifier: MIT
#pragma once
#include <memory_resource>

// External allocation boundary; budget and ownership logic remain real.
class FailingResource : public std::pmr::memory_resource {
 public:
  bool fail_next = false;
  std::size_t live_bytes = 0;

 private:
  void* do_allocate(std::size_t bytes, std::size_t alignment) override {
    if (fail_next) {
      fail_next = false;
      throw std::bad_alloc();
    }
    void* ptr = std::pmr::new_delete_resource()->allocate(bytes, alignment);
    live_bytes += bytes;
    return ptr;
  }
  void do_deallocate(void* ptr, std::size_t bytes, std::size_t alignment) override {
    std::pmr::new_delete_resource()->deallocate(ptr, bytes, alignment);
    live_bytes -= bytes;
  }
  bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override {
    return this == &other;
  }
};
