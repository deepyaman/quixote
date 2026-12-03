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
  // Dedicated workers can retain a ready context. Shared arenas must return
  // to their scheduler between turns so unrelated work can enter the arena.
  virtual bool OwnsWorkers() const noexcept { return false; }
  virtual bool IsWorker() const noexcept = 0;
  virtual void Drain() = 0;
  virtual void Close() = 0;
};
std::unique_ptr<Executor> MakeThreadPool(std::size_t workers);
}  // namespace quixote::detail
