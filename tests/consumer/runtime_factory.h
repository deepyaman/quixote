// SPDX-License-Identifier: MIT
#pragma once
#include <quixote/runtime.h>
#ifdef QUIXOTE_CONSUMER_TBB
#include <quixote/tbb.h>
#include <oneapi/tbb/version.h>
#include <iostream>
#endif

inline std::shared_ptr<quixote::Runtime> MakeConsumerRuntime(quixote::RuntimeOptions options) {
#ifdef QUIXOTE_CONSUMER_TBB
  auto runtime = quixote::MakeTbbRuntime(options);
  std::cout << "oneTBB " << TBB_runtime_version() << " interface "
            << TBB_runtime_interface_version() << '\n';
  return runtime;
#else
  return quixote::Runtime::Make(options);
#endif
}
