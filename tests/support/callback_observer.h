// SPDX-License-Identifier: MIT
#pragma once
#include <latch>
#include <utility>

#include "runtime_factory.h"

namespace quixote::test {

// Observe a controlled callback's return without draining unrelated blocked I/O.
class CallbackObserver : public detail::Executor {
 public:
  explicit CallbackObserver(std::size_t workers) : inner_(MakeTestExecutor(workers)) {}
  static void OnReturn(std::latch& done) { returned_ = &done; }
  static bool InBorrowed() { return borrowed_; }
  bool Submit(std::function<void()> task) override {
    return inner_->Submit([task = std::move(task)]() mutable {
      returned_ = nullptr;
      task();
      task = {};
      if (auto* done = std::exchange(returned_, nullptr)) done->count_down();
    });
  }
  bool TryRunBorrowed(void (*task)(void*) noexcept, void* state) override {
    if (!task) return false;
    struct Call { void (*task)(void*) noexcept; void* state; } call{task, state};
    return inner_->TryRunBorrowed([](void* value) noexcept {
      auto& call = *static_cast<Call*>(value);
      const bool previous = std::exchange(borrowed_, true);
      call.task(call.state);
      borrowed_ = previous;
    }, &call);
  }
  std::size_t capacity() const noexcept override { return inner_->capacity(); }
  std::size_t metadata_bytes() const noexcept override {
    return sizeof(*this) + inner_->metadata_bytes();
  }
  bool IsWorker() const noexcept override { return inner_->IsWorker(); }
  void Drain() override { inner_->Drain(); }
  void Close() override { inner_->Close(); }
 protected:
  std::unique_ptr<detail::Executor> inner_;
 private:
  inline static thread_local std::latch* returned_ = nullptr;
  inline static thread_local bool borrowed_ = false;
};

}  // namespace quixote::test
