// SPDX-License-Identifier: MIT
#include <cstring>
#include <functional>
#include <iostream>
#include <memory_resource>
#include <new>

#include "check.h"
#include "memory.h"
#include "resizable_resource.h"
#include "quixote/error.h"

using namespace quixote;
using namespace quixote::detail;

template <class F>
void Invalid(F&& call) {
  bool caught = false;
  try { call(); }
  catch (const EngineError& error) {
    CHECK(error.code() == ErrorCode::Invalid);
    caught = true;
  }
  CHECK(caught);
}

// Allocate real storage before releasing the old block, guaranteeing movement.
class MovingResource final : public ResizableResource {
 public:
  bool fail_allocate = false, fail_shrink = false;
  int allocations = 0, shrinks = 0, frees = 0;
  std::size_t last_freed_bytes = 0;
  std::function<void()> during_shrink;
  void* Shrink(void* data, std::size_t old_bytes, std::size_t bytes,
               std::size_t alignment) override {
    CHECK(old_bytes == 64);
    CHECK(bytes == 16);
    CHECK(alignment == alignof(std::max_align_t));
    ++shrinks;
    if (during_shrink) during_shrink();
    if (fail_shrink) throw std::bad_alloc();
    void* next = std::pmr::new_delete_resource()->allocate(bytes, alignment);
    std::memcpy(next, data, bytes);
    std::pmr::new_delete_resource()->deallocate(data, old_bytes, alignment);
    return next;
  }
 private:
  void* do_allocate(std::size_t bytes, std::size_t alignment) override {
    ++allocations;
    CHECK(bytes == 64);
    CHECK(alignment == alignof(std::max_align_t));
    if (fail_allocate) throw std::bad_alloc();
    return std::pmr::new_delete_resource()->allocate(bytes, alignment);
  }
  void do_deallocate(void* data, std::size_t bytes, std::size_t alignment) override {
    ++frees;
    last_freed_bytes = bytes;
    CHECK(alignment == alignof(std::max_align_t));
    std::pmr::new_delete_resource()->deallocate(data, bytes, alignment);
  }
  bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override {
    return this == &other;
  }
};

void ExactChargeAndLifetime() {
  auto ledger = std::make_shared<MemoryLedger>();
  auto budget = std::make_shared<QueryBudget>(ledger, 64);
  auto data = MutableBuffer::AllocateResizable(budget, 64);
  const int64_t values[] = {19, -7};
  std::memcpy(data.data(), values, sizeof(values));
  CHECK(ledger->stats().working_live_bytes == 64);
  data.Trim(16);
  CHECK(data.size() == 16);
  CHECK(ledger->stats().working_live_bytes == 16);
  CHECK(std::memcmp(data.data(), values, 16) == 0);
  auto result = std::move(data).Freeze();
  auto alias = result.Slice(8, 8);
  result.Export();
  alias.Export();
  CHECK(ledger->stats().working_live_bytes == 0);
  CHECK(ledger->stats().held_bytes == 16);
  budget.reset();
  CHECK(ledger->stats().active_reserved_bytes == 0);
  result = {};
  CHECK(ledger->stats().held_bytes == 16);
  int64_t last = 0;
  std::memcpy(&last, alias.data(), 8);
  CHECK(last == -7);
  alias = {};
  CHECK(ledger->stats().held_bytes == 0);
  CHECK(ledger->stats().metadata_logical_bytes == 0);
}

void MoveFailureAndClosedBudget() {
  auto ledger = std::make_shared<MemoryLedger>();
  auto budget = std::make_shared<QueryBudget>(ledger, 64);
  auto resource = std::make_shared<MovingResource>();
  auto data = MutableBuffer::AllocateResizable(budget, 64, resource);
  std::memset(data.data(), 37, 64);
  auto* before = data.data();
  resource->fail_shrink = true;
  bool failed = false;
  try { data.Trim(16); } catch (const std::bad_alloc&) { failed = true; }
  CHECK(failed);
  CHECK(data.data() == before && data.size() == 64);
  CHECK(data.data()[63] == std::byte{37});
  CHECK(ledger->stats().working_live_bytes == 64);
  resource->fail_shrink = false;
  resource->during_shrink = [&] {
    CHECK(ledger->stats().working_live_bytes == 64);
    budget->Close();
  };
  data.Trim(16);
  CHECK(data.data() != before && data.size() == 16);
  CHECK(data.data()[15] == std::byte{37});
  CHECK(ledger->stats().working_live_bytes == 16);
  CHECK(ledger->stats().active_reserved_bytes == 0);
  Invalid([&] { data.Trim(8); });
  auto result = std::move(data).Freeze();
  result.Export();
  CHECK(ledger->stats().held_bytes == 16);
  result = {};
  CHECK(resource->allocations == 1 && resource->shrinks == 2);
  CHECK(resource->frees == 1 && resource->last_freed_bytes == 16);
  CHECK(ledger->stats().held_bytes == 0);
  budget.reset();
  CHECK(ledger->stats().metadata_logical_bytes == 0);
}

void ZeroAndRejectedOperations() {
  auto ledger = std::make_shared<MemoryLedger>();
  auto budget = std::make_shared<QueryBudget>(ledger, 64);
  auto resource = std::make_shared<MovingResource>();
  auto data = MutableBuffer::AllocateResizable(budget, 64, resource);
  data.Trim(64);
  Invalid([&] { data.Trim(65); });
  CHECK(resource->shrinks == 0 && resource->frees == 0);
  data.Trim(0);
  CHECK(data.size() == 0 && data.data() == nullptr);
  CHECK(ledger->stats().working_live_bytes == 0);
  CHECK(resource->frees == 1 && resource->last_freed_bytes == 64);
  auto empty = MutableBuffer::AllocateResizable(budget, 0);
  empty.Trim(0);
  MutableBuffer missing;
  Invalid([&] { missing.Trim(0); });
  auto fixed = MutableBuffer::Allocate(budget, 8);
  Invalid([&] { fixed.Trim(0); });
  CHECK(fixed.size() == 8);
  auto sealed = std::move(fixed).Freeze();
  sealed.Export();
  CHECK(!MutableBuffer::TryReuse(budget, sealed, 0).data());
  data = {}; empty = {}; sealed = {}; budget.reset();
  CHECK(resource->frees == 1);
  CHECK(ledger->stats().metadata_logical_bytes == 0);
}

void FailedAllocationRollsBack() {
  auto ledger = std::make_shared<MemoryLedger>();
  auto budget = std::make_shared<QueryBudget>(ledger, 63);
  auto resource = std::make_shared<MovingResource>();
  bool limited = false;
  try { MutableBuffer::AllocateResizable(budget, 64, resource); }
  catch (const EngineError& error) {
    CHECK(error.code() == ErrorCode::ResourceLimit);
    limited = true;
  }
  CHECK(limited && resource->allocations == 0);
  budget = std::make_shared<QueryBudget>(ledger, 64);
  resource->fail_allocate = true;
  bool failed = false;
  try { MutableBuffer::AllocateResizable(budget, 64, resource); }
  catch (const std::bad_alloc&) { failed = true; }
  CHECK(failed && resource->allocations == 1);
  CHECK(ledger->stats().working_live_bytes == 0);
  budget.reset();
  CHECK(ledger->stats().metadata_logical_bytes == 0);
}

int main() {
  try {
    ExactChargeAndLifetime();
    MoveFailureAndClosedBudget();
    ZeroAndRejectedOperations();
    FailedAllocationRollsBack();
    std::cout << "resizable output: payload, accounting, move, failure and lifetime passed\n";
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
