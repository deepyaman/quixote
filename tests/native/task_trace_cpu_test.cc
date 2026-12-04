// SPDX-License-Identifier: MIT
#include "check.h"
#include "task_trace.h"
#include <array>
#include <chrono>
#include <ctime>
#include <fstream>
#include <map>
#include <sstream>
#include <thread>

using namespace quixote::detail;

int main(int argc, char** argv) {
  CHECK(argc == 2);
  task_trace::Recorder recorder(argv[1], 128);
  recorder.Start();
  int owner = 0;
  {
    task_trace::CallerScope caller(true);
    std::jthread worker([&] {
      task_trace::WorkerScope scope;
      task_trace::RuntimeScope runtime(&owner, 1, 1);
      // Control the workload's CPU use, independently of the recorder's clock choice.
      auto cpu = [] {
        timespec time{};
        CHECK(clock_gettime(CLOCK_THREAD_CPUTIME_ID, &time) == 0);
        return uint64_t(time.tv_sec) * 1000000000 + time.tv_nsec;
      };
      task_trace::InitializationScope disabled(false);
      task_trace::InitializationScope initialization(true);
      task_trace::Mark(task_trace::Kind::initialization_owner);
      const auto start = cpu();
      while (cpu() - start < 20000000) {}
      std::this_thread::sleep_for(std::chrono::milliseconds(30));
      task_trace::Mark(task_trace::Kind::initialization_built);
    });
  }
  std::ifstream file(recorder.Save());
  std::string line;
  std::getline(file, line);
  std::getline(file, line);
  std::map<std::string, uint64_t> wall, values, counts;
  while (std::getline(file, line)) {
    std::istringstream row(line);
    std::array<std::string, 6> columns;
    for (auto& column : columns) CHECK(bool(std::getline(row, column, ',')));
    wall[columns[2]] = std::stoull(columns[0]);
    values[columns[2]] = std::stoull(columns[5]);
    ++counts[columns[2]];
  }
  CHECK(values.contains("worker_cpu") && values.contains("caller_cpu"));
  const auto worker_wall = wall["worker_end"] - wall["worker_begin"];
  CHECK(values["worker_cpu"] >= 20000000);
  CHECK(worker_wall > values["worker_cpu"] + 20000000);
  // A process CPU clock would incorrectly charge the busy worker to its waiting caller.
  CHECK(values["caller_cpu"] < values["worker_cpu"] / 2);
  CHECK(counts["initialization_begin"] == 1 && counts["initialization_end"] == 1);
  CHECK(counts["initialization_cpu"] == 1);
  CHECK(values["initialization_cpu"] >= 20000000);
  CHECK(values["initialization_cpu"] <= values["worker_cpu"]);
  CHECK(wall["initialization_end"] == wall["initialization_cpu"]);
  CHECK(wall["initialization_begin"] <= wall["initialization_owner"]);
  CHECK(wall["initialization_owner"] <= wall["initialization_built"]);
  CHECK(wall["initialization_built"] <= wall["initialization_end"]);
  CHECK(wall["initialization_end"] - wall["initialization_begin"] >
      values["initialization_cpu"] + 20000000);
}
