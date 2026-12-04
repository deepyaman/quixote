// SPDX-License-Identifier: MIT
#include <future>
#include <oneapi/tbb/global_control.h>

#include "array_fixture.h"
#include "check.h"
#include "controlled_source.h"
#include "runtime.h"
#include "runtime_factory.h"
#include "quixote/query.h"

using namespace quixote;
using namespace quixote::detail;
using namespace std::chrono_literals;

int main() {
  oneapi::tbb::global_control limit(
      oneapi::tbb::global_control::max_allowed_parallelism, 1);
  auto runtime = MakeTestRuntime({1, 1, 1 << 20});
  Session session(runtime, 4096);
  ControlledCall read;
  unsigned calls = 0;
  auto first = RuntimeAccess::Start(session, [&](QueryState& state, std::size_t index) {
    if (++calls == 1) {
      state.StartIO(index, [&] { read(); });
      return InvokeResult::Waiting;
    }
    return InvokeResult::Finished;
  });
  read.entered.wait();
  const Schema schema{{{"x", Type::Int64, false, {}}}, {}};
  auto query = session.FromTable(Table::FromBatches(schema, {FixtureBatch(schema, {{7}})}));
  auto collecting = std::async(std::launch::async, [&] { return query.Collect(); });
  const bool collected_while_read_held = collecting.wait_for(2s) == std::future_status::ready;
  read.release.count_down();
  CHECK(Values(collecting.get()) == (std::vector<Cell>{7}));
  first->Wait();
  runtime->Close();
  CHECK(collected_while_read_held);
  CHECK(calls == 2);
  CHECK(runtime->stats().working_live_bytes == 0);
  CHECK(runtime->stats().active_reserved_bytes == 0);
}
