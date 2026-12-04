// SPDX-License-Identifier: MIT
#pragma once
#include "executor.h"
#include "quixote/runtime.h"
#ifdef QUIXOTE_TEST_TBB
#include "quixote/tbb.h"
#include "tbb/executor.h"
#endif

inline std::shared_ptr<quixote::Runtime> MakeTestRuntime(quixote::RuntimeOptions options = {}) {
#ifdef QUIXOTE_TEST_TBB
  return quixote::MakeTbbRuntime(options);
#else
  return quixote::Runtime::Make(options);
#endif
}
inline std::unique_ptr<quixote::detail::Executor> MakeTestExecutor(std::size_t workers) {
#ifdef QUIXOTE_TEST_TBB
  return quixote::detail::MakeTbbExecutor(workers);
#else
  return quixote::detail::MakeThreadPool(workers);
#endif
}
