// SPDX-License-Identifier: MIT
#include <chrono>
#include <stdexcept>
#include "trace.h"

int main(int argc, char** argv) {
  if (argc != 2) throw std::runtime_error("expected trace output path");
  using namespace std::chrono_literals;
  probe::Trace trace;
  const auto origin = probe::Clock::now() - 2s;
  trace.Add("origin", origin);
  for (unsigned i = 0; i != 128; ++i) {
    trace.Add("read", origin + 1000016us);
    trace.Add("io", origin + 1000004us);
  }
  trace.Save(argv[1]);
}
