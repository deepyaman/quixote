// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <cstddef>
#include <functional>
#include <memory>

namespace quixote::detail {
class Executor {
 public:
  virtual ~Executor() = default;
  virtual bool Submit(std::function<void()> task) = 0;
  virtual std::size_t capacity() const noexcept = 0;
  virtual std::size_t metadata_bytes() const noexcept = 0;
  // A dedicated worker may continue in place while its executor has no queued
  // external work. Shared arenas return to their scheduler between ready turns.
  virtual bool CanContinueInPlace(std::size_t runtime_queued = 0) const noexcept {
    (void)runtime_queued;
    return false;
  }
  virtual bool IsWorker() const noexcept = 0;
  virtual void Drain() = 0;
  virtual void Close() = 0;
};
std::unique_ptr<Executor> MakeThreadPool(std::size_t workers);
}  // namespace quixote::detail
