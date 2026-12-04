// SPDX-License-Identifier: MIT
#pragma once
#include <latch>

// Real blocking work held at an external I/O boundary, with deterministic release.
struct ControlledCall {
  std::latch entered{1};
  std::latch release{1};
  void operator()() {
    entered.count_down();
    release.wait();
  }
};
