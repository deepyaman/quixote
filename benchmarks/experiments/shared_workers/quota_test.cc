// SPDX-License-Identifier: MIT
#include <memory>

#include "check.h"
#include "controlled_source.h"
#include "runtime.h"
#include "runtime_factory.h"

using namespace quixote;
using namespace quixote::detail;
using namespace std::chrono_literals;

int main() {
  auto runtime = MakeTestRuntime({1, 1, 1 << 20});
  Session session(runtime, 4096);
  ControlledCall body, cleanup;
  auto owner = std::shared_ptr<int>(new int(17), [&](int* value) {
    cleanup();
    delete value;
  });
  auto first = RuntimeAccess::Start(session, [owner, &body](QueryState&, std::size_t) {
    body();
    return InvokeResult::Finished;
  });
  owner.reset();
  body.entered.wait();
  unsigned calls = 0;
  auto next = RuntimeAccess::Start(session, [&](QueryState&, std::size_t) {
    ++calls;
    return InvokeResult::Finished;
  });
  body.release.count_down();
  cleanup.entered.wait();
  const bool ran_during_cleanup = next->WaitFor(25ms);
  cleanup.release.count_down();
  first->Wait();
  next->Wait();
  runtime->Close();
  CHECK(!ran_during_cleanup && calls == 1);
  CHECK(runtime->stats().working_live_bytes == 0);
  CHECK(runtime->stats().active_reserved_bytes == 0);
}
