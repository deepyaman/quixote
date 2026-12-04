// SPDX-License-Identifier: MIT
// Linux diagnostic preload. It does not alter the engine or oneTBB runtime.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static int trace_fd = -1;
static int (*next_key_create)(pthread_key_t*, void (*)(void*));
static pthread_once_t resolve_once = PTHREAD_ONCE_INIT;
typedef void (*Destructor)(void*);
static _Atomic(Destructor) tbb_destructor;
static _Atomic(uintptr_t) destructor_offset;
static _Atomic(pthread_key_t) traced_key;
static atomic_uint records;

static void Resolve(void) {
  *(void**)(&next_key_create) = dlsym(RTLD_NEXT, "pthread_key_create");
  if (!next_key_create) _exit(120);
}

__attribute__((constructor)) static void OpenTrace(void) {
  const char* path = getenv("QUIXOTE_TLS_TRACE");
  if (!path) return;
  if (*path != '/') _exit(121);
  trace_fd = open(path, O_CREAT | O_EXCL | O_APPEND | O_WRONLY, 0600);
  if (trace_fd < 0) _exit(121);
  const char header[] = "tid,key,begin_ns,end_ns,cpu_ns,dtor_offset\n";
  if (write(trace_fd, header, sizeof(header) - 1) != sizeof(header) - 1) _exit(122);
}

static uint64_t Now(clockid_t clock) {
  struct timespec value;
  if (clock_gettime(clock, &value)) _exit(124);
  return (uint64_t)value.tv_sec * 1000000000 + (uint64_t)value.tv_nsec;
}

static void TraceDestructor(void* value) {
  const uint64_t begin = Now(CLOCK_MONOTONIC);
  const uint64_t cpu_begin = Now(CLOCK_THREAD_CPUTIME_ID);
  atomic_load(&tbb_destructor)(value);
  const uint64_t cpu = Now(CLOCK_THREAD_CPUTIME_ID) - cpu_begin;
  const uint64_t end = Now(CLOCK_MONOTONIC);
  if (trace_fd < 0) return;
  if (atomic_fetch_add(&records, 1) >= 8192) _exit(123);
  char row[256];
  const int length = snprintf(row, sizeof(row), "%ld,%u,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIxPTR "\n",
      syscall(SYS_gettid), (unsigned)atomic_load(&traced_key), begin, end, cpu,
      atomic_load(&destructor_offset));
  if (length <= 0 || (size_t)length >= sizeof(row) || write(trace_fd, row, length) != length)
    _exit(122);
}

int pthread_key_create(pthread_key_t* key, void (*destructor)(void*)) {
  pthread_once(&resolve_once, Resolve);
  if (destructor && getenv("QUIXOTE_TLS_TRACE")) {
    Dl_info info;
    if (dladdr((void*)destructor, &info) && info.dli_fname && strstr(info.dli_fname, "libtbb.so")) {
      Destructor expected = NULL;
      if (atomic_compare_exchange_strong(&tbb_destructor, &expected, destructor)) {
        atomic_store(&destructor_offset, (uintptr_t)destructor - (uintptr_t)info.dli_fbase);
        const int result = next_key_create(key, TraceDestructor);
        if (!result) atomic_store(&traced_key, *key);
        return result;
      }
    }
  }
  return next_key_create(key, destructor);
}
