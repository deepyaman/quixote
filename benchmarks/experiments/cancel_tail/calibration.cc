// SPDX-License-Identifier: MIT
#include <atomic>
#include <iostream>
#include <pthread.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <oneapi/tbb/task_arena.h>
#include <oneapi/tbb/task_group.h>

struct State {
  oneapi::tbb::task_arena arena{1, 0};
  pthread_key_t key;
  std::atomic<int> calls{0}, destructors{0};
  long tid = 0;
};

int main() {
  State state;
  if (pthread_key_create(&state.key, +[](void* value) {
    ++static_cast<State*>(value)->destructors;
  })) return 1;
  state.arena.initialize();
  pthread_t caller;
  if (pthread_create(&caller, nullptr, +[](void* value) -> void* {
    auto& state = *static_cast<State*>(value);
    state.tid = syscall(SYS_gettid);
    if (pthread_setspecific(state.key, value)) return nullptr;
    state.arena.execute([&] {
      oneapi::tbb::task_group group;
      group.run([&] { ++state.calls; });
      group.wait();
    });
    return value;
  }, &state)) return 2;
  void* returned = nullptr;
  if (pthread_join(caller, &returned)) return 3;
  if (returned != &state || state.calls != 1 || state.destructors != 1) return 4;
  pthread_key_delete(state.key);
  std::cout << "{\"tid\":" << state.tid << ",\"tasks\":1,\"foreign_destructors\":1,\"return_forwarded\":true}\n";
}
