// SPDX-License-Identifier: MIT
#include "quixote/interchange.h"
#include "array_fixture.h"
#include "c_producer.h"
#include "failing_new.h"

namespace {
std::shared_ptr<quixote::Runtime> runtime;
std::unique_ptr<quixote::Session> session;
}
extern "C" int fixture_make_stream(ArrowArrayStream* out, int mode) noexcept {
  try {
    using namespace quixote;
    runtime = Runtime::Make({1, 1, 65536});
    session = std::make_unique<Session>(runtime, 32768);
    ArrowArrayStream input{};
    ProduceStream(&input, std::make_shared<CCounts>(), mode == 1);
    if (mode == 2) {
      input.get_next = [](ArrowArrayStream*, ArrowArray*) { return EIO; };
      input.get_last_error = [](ArrowArrayStream*) {
        return "producer failure with a deliberately long diagnostic to exercise allocation "
          "while copying the error into C Stream state; the producer's original failure "
          "must remain EIO even when the caller thread cannot allocate diagnostic memory";
      };
    }
    auto source = ImportStream(&input);
    auto stream = session->FromSource(source).Stream();
    if (mode == 2) CHECK(stream.WaitFor(std::chrono::seconds(5)));
    ExportStream(std::move(stream), out);
    return 0;
  } catch (...) { return EIO; }
}
extern "C" int fixture_make_table(ArrowArrayStream* out, int empty) noexcept {
  try {
    using namespace quixote;
    Schema schema{{{"x", Type::Int64, false}}};
    if (empty) ExportTable(Table::FromBatches(schema, {}), out);
    else {
      auto batch = FixtureBatch(schema, {{7, 19}});
      ExportTable(Table::FromBatches(schema, {batch, batch}), out);
    }
    return 0;
  } catch (...) { return EIO; }
}
extern "C" void fixture_close_runtime() noexcept {
  if (runtime) runtime->Close();
  session.reset(); runtime.reset();
}
extern "C" void fixture_fail_allocations(int enabled) noexcept { FailNewAfter(enabled ? 0 : -1); }
extern "C" int fixture_failed_allocations() noexcept { return FailedNewCount(); }
