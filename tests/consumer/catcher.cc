// SPDX-License-Identifier: MIT
#include <iostream>
#include <new>
#include <string>
#ifdef QUIXOTE_DYNAMIC_ERROR
#include <dlfcn.h>
#include <memory>
#endif

#include "check.h"
#include "quixote/error.h"

extern "C" void ThrowBudgetError();
extern "C" void ThrowAllocationError();

int main(int argc, char** argv) {
#ifdef QUIXOTE_DYNAMIC_ERROR
  std::unique_ptr<void, decltype(&dlclose)> library(nullptr, dlclose);
#endif
  try {
#ifdef QUIXOTE_DYNAMIC_ERROR
    CHECK(argc == 2);
    library.reset(dlopen(argv[1], RTLD_NOW | RTLD_LOCAL));
    CHECK(library);
    auto ThrowBudgetError = reinterpret_cast<void (*)()>(dlsym(library.get(), "ThrowBudgetError"));
    auto ThrowAllocationError = reinterpret_cast<void (*)()>(dlsym(library.get(), "ThrowAllocationError"));
    CHECK(ThrowBudgetError && ThrowAllocationError);
#endif
    // Pull our own error implementation from the static archive as an embedding
    // application would; the loaded module also contains that implementation.
    quixote::EngineError local(quixote::ErrorCode::Invalid, "local exception");
    CHECK(local.code() == quixote::ErrorCode::Invalid);
    bool budget_caught = false;
    try {
      ThrowBudgetError();
    } catch (const quixote::EngineError& error) {
      budget_caught = true;
      CHECK(error.code() == quixote::ErrorCode::ResourceLimit);
      CHECK(std::string(error.what()) == "query reservation exceeded");
    }
    CHECK(budget_caught);
    bool allocation_caught = false;
    try {
      ThrowAllocationError();
    } catch (const quixote::EngineError&) {
      CHECK(false);
    } catch (const std::bad_alloc&) {
      allocation_caught = true;
    }
    CHECK(allocation_caught);
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
