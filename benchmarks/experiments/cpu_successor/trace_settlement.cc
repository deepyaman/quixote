// SPDX-License-Identifier: MIT
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <string>

#include "check.h"
#include "runtime_factory.h"
#include "task_trace.h"

using namespace quixote::detail;

int main(int argc, char** argv) {
  CHECK(argc == 2);
  task_trace::Recorder recorder(argv[1], 4096);
  auto pool = MakeTestExecutor(1);
  unsigned calls = 0, queued = 1;
  std::function<void()> step;
  step = [&] {
    task_trace::RuntimeScope scope(&step, task_trace::NextID(), 1);
    if (++calls == 32) return;
    std::function<void()> next = step;
    if (!pool->TrySubmitNext(next)) {
      ++queued;
      if (!pool->Submit(TaskRole::Cpu, std::move(next))) std::terminate();
    }
  };
  recorder.Start();
  CHECK(pool->Submit(TaskRole::Cpu, step));
  pool->Drain();
  pool->Close();
  const auto path = recorder.Save();
  std::cout << path << '\n';
  CHECK(calls == 32 && queued > 1 && queued < calls);
  struct Span { uint64_t captures = 0, settled = 0, end = 0; };
  std::map<uint64_t, Span> tasks;
  std::ifstream input(path);
  std::string line;
  CHECK(std::getline(input, line) && std::getline(input, line));
  while (std::getline(input, line)) {
    std::istringstream fields(line);
    std::string ns, tid, event, object, task;
    CHECK(std::getline(fields, ns, ',') && std::getline(fields, tid, ',') &&
          std::getline(fields, event, ',') && std::getline(fields, object, ',') &&
          std::getline(fields, task, ','));
    auto& span = tasks[std::stoull(task)];
    if (event == "captures_released") span.captures = std::stoull(ns);
    if (event == "executor_settled") span.settled = std::stoull(ns);
    if (event == "worker_end") span.end = std::stoull(ns);
  }
  unsigned settled = 0;
  for (const auto& [id, span] : tasks) {
    CHECK(id && span.captures && span.end >= span.captures);
    if (span.settled) {
      CHECK(span.captures <= span.settled && span.settled <= span.end);
      ++settled;
    }
  }
  CHECK(tasks.size() == calls);
  CHECK(settled == queued);
}
