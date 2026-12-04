// SPDX-License-Identifier: MIT
#include <latch>
#include <thread>
#include "check.h"
#include "runtime.h"
#include "runtime_factory.h"

using namespace quixote;
using namespace quixote::detail;

Executor* cpu = nullptr;
std::unique_ptr<Executor> MakeCpu(std::size_t workers) {
  auto result = MakeTestExecutor(workers);
  cpu = result.get();
  return result;
}

int main() {
  auto runtime = RuntimeAccess::Make({1, 1, 1 << 20}, MakeCpu);
  Session session(runtime, 4096);
  std::latch read_entered(1), release_read(1);
  std::thread::id read_thread, resumed_thread;
  unsigned calls = 0;
  auto query = RuntimeAccess::Start(session, [&](QueryState& state, std::size_t context) {
    CHECK(cpu->IsWorker());
    if (calls++ == 0) {
      state.StartIO(context, [&] {
        read_thread = std::this_thread::get_id();
        read_entered.count_down();
        release_read.wait();
      });
      return InvokeResult::Waiting;
    }
    resumed_thread = std::this_thread::get_id();
    return InvokeResult::Finished;
  });
  read_entered.wait();
  cpu->Drain();
  release_read.count_down();
  query->Wait();
  cpu->Drain();
  runtime->Close();
  CHECK(calls == 2 && resumed_thread == read_thread);
  CHECK(runtime->stats().working_live_bytes == 0);
  CHECK(runtime->stats().active_reserved_bytes == 0);
}
