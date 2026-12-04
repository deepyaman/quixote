// SPDX-License-Identifier: MIT
#include "check.h"
#include "runtime_factory.h"
#include "runtime.h"
#include <array>
#include <iostream>
#include <latch>

int main() try {
  using namespace quixote;
  using namespace quixote::detail;
  auto runtime = MakeTestRuntime({1, 1, 8 << 20});
  Session session(runtime, 1 << 20);
  std::latch first_entered(1), first_release(1), second_entered(1), second_release(1);
  unsigned driver_calls = 0, older_calls = 0, completed = 0;
  std::array<unsigned, 3> order{};
  auto driver = RuntimeAccess::Start(session, [&](QueryState&, std::size_t) {
    if (++driver_calls == 1) {
      first_entered.count_down();
      first_release.wait();
      return InvokeResult::Ready;
    }
    second_entered.count_down();
    second_release.wait();
    return InvokeResult::Finished;
  });
  first_entered.wait();
  auto older = RuntimeAccess::Start(session, [&](QueryState&, std::size_t) {
    if (++older_calls == 1) return InvokeResult::Ready;
    order[completed++] = 2;
    return InvokeResult::Finished;
  });
  first_release.count_down();
  second_entered.wait();
  auto first = RuntimeAccess::Start(session, [&](QueryState&, std::size_t) {
    order[completed++] = 1;
    return InvokeResult::Finished;
  });
  auto second = RuntimeAccess::Start(session, [&](QueryState&, std::size_t) {
    order[completed++] = 3;
    return InvokeResult::Finished;
  });
  second_release.count_down();
  driver->Wait();
  older->Wait();
  first->Wait();
  second->Wait();
  CHECK(order == (std::array<unsigned, 3>{1, 2, 3}));
  CHECK(driver_calls == 2 && older_calls == 2 && completed == 3);
  const auto stats = runtime->stats();
  CHECK(stats.active_reserved_bytes == 0 && stats.working_live_bytes == 0);
  CHECK(stats.held_bytes == 0 && stats.imported_logical_bytes == 0);
} catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}
