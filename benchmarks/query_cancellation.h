// SPDX-License-Identifier: MIT
#pragma once
#include <chrono>
#include <cstdint>
#include <functional>
#include <vector>
#include <quixote/query.h>

namespace arrow {
class MemoryPool;
class Table;
namespace acero { struct Declaration; }
namespace internal { class ThreadPool; }
}

namespace probe {
struct CancellationOptions {
  std::size_t iterations, clients, contexts;
  std::chrono::microseconds delay;
};
struct CancelSample {
  std::size_t index;
  uint64_t issue_ns = 0, scheduled_ns = 0, request_begin_ns = 0, request_return_ns = 0;
  uint64_t observed_ns = 0, released_ns = 0;
  bool cancelled = false;
};
struct CancellationReport {
  struct ExecutorSettlement {
    std::size_t trial;
    int pending_before, pending_after;
    uint64_t begin_ns, finished_ns;
  };
  std::vector<CancelSample> samples;
  std::vector<ExecutorSettlement> executor_settlements;
  std::size_t cancelled = 0, completed = 0, unrelated_verified = 0;
};
CancellationReport MeasureCancellation(const CancellationOptions&, quixote::Session&,
    quixote::Runtime&, const quixote::Query&, const quixote::Query& retry,
    const std::function<void(const quixote::Table&)>& validate,
    const std::function<void(const quixote::Table&)>& validate_retry);
CancellationReport MeasureAceroCancellation(const CancellationOptions&,
    const arrow::acero::Declaration&, const arrow::acero::Declaration& retry,
    arrow::MemoryPool&, arrow::internal::ThreadPool&,
    const std::function<void(const std::shared_ptr<arrow::Table>&)>& validate,
    const std::function<void(const std::shared_ptr<arrow::Table>&)>& validate_retry);
}  // namespace probe
