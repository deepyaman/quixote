// SPDX-License-Identifier: MIT
#pragma once
#include "query_cancellation.h"
#include "task_trace.h"
#include <exception>
#include <latch>
#include <limits>
#include <stdexcept>
#include <thread>
#include <quixote/error.h>

namespace probe::cohort {
using Clock = std::chrono::steady_clock;
inline uint64_t Now() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
      Clock::now().time_since_epoch()).count();
}
template<class Backend>
CancellationReport Measure(const CancellationOptions& options, Backend& backend) {
  if (!options.iterations || !options.clients ||
      options.clients > std::size_t(std::latch::max()) ||
      options.iterations > std::numeric_limits<std::size_t>::max() / options.clients)
    throw std::invalid_argument("invalid cancellation sample count");
  CancellationReport report;
  report.samples.resize(options.iterations * options.clients);
  for (std::size_t trial = 0; trial < options.iterations; ++trial) {
    backend.Prepare(options.clients);
    std::vector<std::exception_ptr> failures(options.clients);
    std::vector<std::jthread> callers;
    std::latch ready(options.clients), go(1), issued(options.clients);
    bool abort_start = false;
    try {
      for (std::size_t i = 0; i < options.clients; ++i) {
        callers.emplace_back([&, i] {
          QUIXOTE_TRACE(quixote::detail::task_trace::RegisterThread();)
          ready.count_down();
          go.wait();
          if (abort_start) return;
          auto& sample = report.samples[trial * options.clients + i];
          sample.index = trial * options.clients + i;
          sample.issue_ns = Now();
          QUIXOTE_TRACE(quixote::detail::task_trace::CallerScope scope(false, sample.index);)
          bool registered = false;
          try {
            sample.cancelled = backend.Collect(i, [&] {
              registered = true;
              issued.count_down();
            });
          } catch (const quixote::EngineError& error) {
            if (error.code() == quixote::ErrorCode::Cancelled) sample.cancelled = true;
            else failures[i] = std::current_exception();
          } catch (...) { failures[i] = std::current_exception(); }
          if (!registered) issued.count_down();
          sample.observed_ns = Now();
        });
      }
      ready.wait();
    } catch (...) {
      abort_start = true;
      go.count_down();
      for (auto& caller : callers) caller.join();
      throw;
    }
    const auto scheduled = Clock::now() + options.delay;
    const auto scheduled_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        scheduled.time_since_epoch()).count();
    go.count_down();
    issued.wait();
    std::this_thread::sleep_until(scheduled);
    const auto begin = Now();
    backend.Cancel();
    const auto returned = Now();
    for (auto& caller : callers) caller.join();
    for (std::size_t i = 0; i < options.clients; ++i) {
      auto& sample = report.samples[trial * options.clients + i];
      sample.scheduled_ns = scheduled_ns;
      sample.request_begin_ns = begin;
      sample.request_return_ns = returned;
      if (failures[i]) std::rethrow_exception(failures[i]);
      if (sample.cancelled) ++report.cancelled;
      else { backend.Validate(i); ++report.completed; }
    }
    backend.Release();
    const auto released = Now();
    for (std::size_t i = 0; i < options.clients; ++i)
      report.samples[trial * options.clients + i].released_ns = released;
    backend.Settle(report, trial);
    backend.Retry();
    ++report.unrelated_verified;
  }
  backend.Reuse();
  return report;
}
}  // namespace probe::cohort
