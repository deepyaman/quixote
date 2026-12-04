// SPDX-License-Identifier: MIT
#include <atomic>
#include <latch>
#include <oneapi/tbb/global_control.h>

#include "check.h"
#include "runtime_factory.h"

using quixote::detail::TaskRole;

int main() {
  oneapi::tbb::global_control limit(
      oneapi::tbb::global_control::max_allowed_parallelism, 3);
  auto executor = MakeTestExecutor(2);
  std::latch entered(4), release(1);
  std::atomic<unsigned> calls{0};
  for (auto role : {TaskRole::Cpu, TaskRole::IO}) {
    for (unsigned i = 0; i != 2; ++i) {
      CHECK(executor->Submit(role, [&] {
        entered.count_down();
        release.wait();
        ++calls;
      }));
    }
  }
  entered.wait();
  const bool cpu_queued = executor->Submit(TaskRole::Cpu, [&] { ++calls; });
  const bool io_queued = executor->Submit(TaskRole::IO, [&] { ++calls; });
  release.count_down();
  executor->Drain();
  executor->Close();
  CHECK(cpu_queued && io_queued);
  CHECK(calls == 6);
}
