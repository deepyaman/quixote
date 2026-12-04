// SPDX-License-Identifier: MIT
#include <exception>
#include <iostream>
#include <string>

#include "check.h"
#include "quixote/error.h"

int main() {
  try {
    // A task stores an error beyond the lifetime of its local diagnostic.
    std::exception_ptr failure;
    {
      std::string diagnostic = "column x is unavailable";
      try {
        throw quixote::EngineError(quixote::ErrorCode::Invalid, diagnostic);
      } catch (...) {
        failure = std::current_exception();
      }
      diagnostic.assign("reused scratch");
    }
    bool caught = false;
    try {
      std::rethrow_exception(failure);
    } catch (const quixote::EngineError& error) {
      caught = true;
      CHECK(error.code() == quixote::ErrorCode::Invalid);
      CHECK(std::string(error.what()) == "column x is unavailable");
    }
    CHECK(caught);
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
