// SPDX-License-Identifier: MIT
#include <limits>
#include <string>
#include <oneapi/tbb/version.h>
#include "check.h"
#include "quixote/error.h"
#include "quixote/tbb.h"

// Inject only the dependency's version-reporting boundary. This tests our
// rejection diagnostic, not ABI compatibility with an actual older library.
int reported_interface = TBB_INTERFACE_VERSION;
extern "C" int TBB_runtime_interface_version() { return reported_interface; }
extern "C" const char* TBB_runtime_version() { return "test runtime"; }

int main() {
  for (int version : {TBB_INTERFACE_VERSION - 1, (TBB_INTERFACE_VERSION_MAJOR + 1) * 1000}) {
    reported_interface = version;
    bool rejected = false;
    try { quixote::MakeTbbRuntime(); }
    catch (const quixote::EngineError& error) {
      rejected = error.code() == quixote::ErrorCode::NotImplemented &&
                 std::string(error.what()).find("test runtime") != std::string::npos &&
                 std::string(error.what()).find(std::to_string(version)) != std::string::npos;
    }
    CHECK(rejected);
  }
  reported_interface = TBB_INTERFACE_VERSION;
  auto runtime = quixote::MakeTbbRuntime();
  runtime->Close();
  bool rejected = false;
  try { quixote::MakeTbbRuntime({std::numeric_limits<std::size_t>::max(), 1, 4096}); }
  catch (const quixote::EngineError& error) { rejected = error.code() == quixote::ErrorCode::Invalid; }
  CHECK(rejected);
}
