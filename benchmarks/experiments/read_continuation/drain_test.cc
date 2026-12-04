// SPDX-License-Identifier: MIT
#include <future>
#include "check.h"
#include "controlled_source.h"
#include "runtime.h"
#include "runtime_factory.h"
using namespace quixote;
using namespace quixote::detail;
using namespace std::chrono_literals;
Executor* cpu;
std::unique_ptr<Executor> MakeCpu(std::size_t n) {
  auto p=MakeTestExecutor(n);cpu=p.get();return p;
}
int main() {
  auto runtime=RuntimeAccess::Make({1,1,1<<20},MakeCpu);
  Session session(runtime,4096);
  ControlledCall io,body;
  int steps=0;
  auto query=RuntimeAccess::Start(session,[&](QueryState& state,std::size_t index) {
    if(steps++==0) {state.StartIO(index,[&]{io();});return InvokeResult::Waiting;}
    CHECK(cpu->IsWorker());body();return InvokeResult::Finished;
  });
  io.entered.wait();cpu->Drain();io.release.count_down();body.entered.wait();
  std::latch started(1);
  auto draining=std::async(std::launch::async,[&]{started.count_down();cpu->Drain();});
  started.wait();
  const bool waited=draining.wait_for(25ms)==std::future_status::timeout;
  body.release.count_down();draining.get();query->Wait();runtime->Close();
  CHECK(waited&&steps==2);
}
