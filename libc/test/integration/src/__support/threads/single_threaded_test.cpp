//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Integration test for single-threaded tracking and thread identifier caching.
///
//===----------------------------------------------------------------------===//

#include "hdr/errno_macros.h"
#include "hdr/pthread_macros.h"
#include "hdr/sched_macros.h"
#include "hdr/signal_macros.h"
#include "hdr/stdint_proxy.h"
#include "hdr/sys_mman_macros.h"
#include "hdr/sys_wait_macros.h"
#include "hdr/types/pid_t.h"
#include "src/__support/CPP/atomic.h"
#include "src/__support/CPP/optional.h"
#include "src/__support/CPP/scope.h"
#include "src/__support/OSUtil/exit.h"
#include "src/__support/OSUtil/linux/syscall_wrappers/gettid.h"
#include "src/__support/threads/identifier.h"
#include "src/__support/threads/raw_mutex.h"
#include "src/__support/threads/single_threaded.h"
#include "src/pthread/pthread_create.h"
#include "src/pthread/pthread_join.h"
#include "src/pthread/pthread_mutex_destroy.h"
#include "src/pthread/pthread_mutex_init.h"
#include "src/pthread/pthread_mutex_trylock.h"
#include "src/pthread/pthread_mutex_unlock.h"
#include "src/pthread/pthread_mutexattr_destroy.h"
#include "src/pthread/pthread_mutexattr_init.h"
#include "src/pthread/pthread_mutexattr_setpshared.h"
#include "src/sched/clone.h"
#include "src/sched/sched_yield.h"
#include "src/sys/mman/mmap.h"
#include "src/sys/mman/munmap.h"
#include "src/sys/wait/waitpid.h"
#include "src/unistd/fork.h"
#include "test/IntegrationTest/test.h"

#include <pthread.h>

namespace {

struct FirstThreadTransitionState {
  LIBC_NAMESPACE::RawMutex mutex;
  LIBC_NAMESPACE::cpp::Atomic<int> child_started{0};
  LIBC_NAMESPACE::cpp::Atomic<int> child_acquired{0};
  int payload{0};
  bool child_saw_tcb{false};
  bool child_saw_single_threaded{true};
  bool child_tid_matched{false};
  int observed_payload{0};
};

struct ContentionState {
  LIBC_NAMESPACE::RawMutex mutex;
  LIBC_NAMESPACE::cpp::Atomic<int> ready{0};
  int count{0};
  unsigned spin_count{0};
};

} // namespace

static void check_single_threaded_startup_and_tid_cache() {
  ASSERT_TRUE(LIBC_NAMESPACE::has_libc_tcb());
  ASSERT_TRUE(LIBC_NAMESPACE::is_single_threaded());

  pid_t *cache = LIBC_NAMESPACE::internal::get_tid_cache();
  ASSERT_NE(cache, nullptr);

  pid_t kernel_tid = LIBC_NAMESPACE::linux_syscalls::gettid();
  ASSERT_TRUE(kernel_tid > static_cast<pid_t>(0));
  ASSERT_EQ(*cache, kernel_tid);
  ASSERT_EQ(LIBC_NAMESPACE::internal::gettid(), kernel_tid);

  // Exercise the cache-miss slow path and restore the cached TID.
  LIBC_NAMESPACE::internal::force_set_tid(0);
  ASSERT_EQ(*cache, static_cast<pid_t>(0));
  ASSERT_EQ(LIBC_NAMESPACE::internal::gettid(), kernel_tid);
  LIBC_NAMESPACE::internal::force_set_tid(kernel_tid);
  ASSERT_EQ(*cache, kernel_tid);
  ASSERT_EQ(LIBC_NAMESPACE::internal::gettid(), kernel_tid);

  // Exercise single-threaded RawMutex fast path.
  LIBC_NAMESPACE::RawMutex mutex;
  ASSERT_TRUE(mutex.lock());
  ASSERT_FALSE(mutex.try_lock());
  ASSERT_TRUE(mutex.unlock());
  ASSERT_FALSE(mutex.unlock());
}

static void check_pre_mt_fork_and_pshared_mutex() {
  struct SharedState {
    LIBC_NAMESPACE::RawMutex raw_mutex;
    pthread_mutex_t pshared_mutex;
    LIBC_NAMESPACE::cpp::Atomic<int> ready{0};
    int raw_count{0};
    int pthread_count{0};
  };

  void *addr =
      LIBC_NAMESPACE::mmap(nullptr, sizeof(SharedState), PROT_READ | PROT_WRITE,
                           MAP_ANONYMOUS | MAP_SHARED, -1, 0);
  ASSERT_NE(addr, MAP_FAILED);
  LIBC_NAMESPACE::cpp::scope_exit unmap_guard(
      [addr]() { LIBC_NAMESPACE::munmap(addr, sizeof(SharedState)); });

  auto *shared = reinterpret_cast<SharedState *>(addr);
  LIBC_NAMESPACE::RawMutex::init(&shared->raw_mutex);
  shared->ready.store(0, LIBC_NAMESPACE::cpp::MemoryOrder::RELAXED);
  shared->raw_count = 0;
  shared->pthread_count = 0;

  pthread_mutexattr_t attr;
  ASSERT_EQ(LIBC_NAMESPACE::pthread_mutexattr_init(&attr), 0);
  LIBC_NAMESPACE::cpp::scope_exit attr_guard(
      [&attr]() { LIBC_NAMESPACE::pthread_mutexattr_destroy(&attr); });
  ASSERT_EQ(LIBC_NAMESPACE::pthread_mutexattr_setpshared(
                &attr, PTHREAD_PROCESS_SHARED),
            0);
  ASSERT_EQ(LIBC_NAMESPACE::pthread_mutex_init(&shared->pshared_mutex, &attr),
            0);
  LIBC_NAMESPACE::cpp::scope_exit mutex_guard([shared]() {
    LIBC_NAMESPACE::pthread_mutex_destroy(&shared->pshared_mutex);
  });

  constexpr int ITERS = 2000;
  pid_t parent_tid = LIBC_NAMESPACE::internal::gettid();
  pid_t pid = LIBC_NAMESPACE::fork();
  ASSERT_TRUE(pid >= static_cast<pid_t>(0));

  if (pid == 0) {
    // Child of a never-MT process remains single-threaded and gets its own TID.
    if (!LIBC_NAMESPACE::has_libc_tcb() ||
        !LIBC_NAMESPACE::is_single_threaded())
      LIBC_NAMESPACE::internal::exit(1);
    pid_t child_kernel_tid = LIBC_NAMESPACE::linux_syscalls::gettid();
    if (child_kernel_tid == parent_tid ||
        LIBC_NAMESPACE::internal::gettid() != child_kernel_tid)
      LIBC_NAMESPACE::internal::exit(2);

    shared->ready.store(1, LIBC_NAMESPACE::cpp::MemoryOrder::RELEASE);
    for (int i = 0; i < ITERS; ++i) {
      if ((i & 1) == 0) {
        while (!shared->raw_mutex.try_lock(/*is_shared=*/true))
          LIBC_NAMESPACE::sched_yield();
      } else {
        shared->raw_mutex.lock(LIBC_NAMESPACE::cpp::nullopt, /*is_shared=*/true,
                               /*spin_count=*/0);
      }
      ++shared->raw_count;
      shared->raw_mutex.unlock(/*is_pshared=*/true);

      int rc;
      while ((rc = LIBC_NAMESPACE::pthread_mutex_trylock(
                  &shared->pshared_mutex)) == EBUSY)
        LIBC_NAMESPACE::sched_yield();
      if (rc != 0)
        LIBC_NAMESPACE::internal::exit(3);
      ++shared->pthread_count;
      if (LIBC_NAMESPACE::pthread_mutex_unlock(&shared->pshared_mutex) != 0)
        LIBC_NAMESPACE::internal::exit(4);
    }
    LIBC_NAMESPACE::internal::exit(0);
  }

  while (shared->ready.load(LIBC_NAMESPACE::cpp::MemoryOrder::ACQUIRE) == 0)
    LIBC_NAMESPACE::sched_yield();

  for (int i = 0; i < ITERS; ++i) {
    if ((i & 1) == 0) {
      shared->raw_mutex.lock(LIBC_NAMESPACE::cpp::nullopt, /*is_shared=*/true,
                             /*spin_count=*/0);
    } else {
      while (!shared->raw_mutex.try_lock(/*is_shared=*/true))
        LIBC_NAMESPACE::sched_yield();
    }
    ++shared->raw_count;
    shared->raw_mutex.unlock(/*is_pshared=*/true);

    int rc;
    while ((rc = LIBC_NAMESPACE::pthread_mutex_trylock(
                &shared->pshared_mutex)) == EBUSY)
      LIBC_NAMESPACE::sched_yield();
    ASSERT_EQ(rc, 0);
    ++shared->pthread_count;
    ASSERT_EQ(LIBC_NAMESPACE::pthread_mutex_unlock(&shared->pshared_mutex), 0);
  }

  int status = 0;
  ASSERT_EQ(LIBC_NAMESPACE::waitpid(pid, &status, 0), pid);
  ASSERT_TRUE(WIFEXITED(status));
  ASSERT_EQ(WEXITSTATUS(status), 0);
  ASSERT_EQ(shared->raw_count, 2 * ITERS);
  ASSERT_EQ(shared->pthread_count, 2 * ITERS);
  ASSERT_TRUE(LIBC_NAMESPACE::is_single_threaded());
}

#ifndef LIBC_TEST_UNDER_EMULATOR
alignas(16) static uint8_t clone_child_stack[64 * 1024];

static int clone_vm_child(void *arg) {
  auto *observed_st = static_cast<LIBC_NAMESPACE::cpp::Atomic<int> *>(arg);
  observed_st->store(LIBC_NAMESPACE::is_single_threaded() ? 1 : 0,
                     LIBC_NAMESPACE::cpp::MemoryOrder::RELEASE);
  return 0;
}

static void check_clone_vm_transitions_to_multithreaded() {
  // Run inside a forked child so the main test process remains single-threaded
  // for the subsequent pthread_create() transition check.
  pid_t pid = LIBC_NAMESPACE::fork();
  ASSERT_TRUE(pid >= static_cast<pid_t>(0));
  if (pid == 0) {
    if (!LIBC_NAMESPACE::is_single_threaded())
      LIBC_NAMESPACE::internal::exit(1);
    LIBC_NAMESPACE::cpp::Atomic<int> child_saw_st{-1};
    pid_t cpid = LIBC_NAMESPACE::clone(
        clone_vm_child, clone_child_stack + sizeof(clone_child_stack),
        CLONE_VM | CLONE_VFORK | SIGCHLD, &child_saw_st);
    if (cpid <= 0)
      LIBC_NAMESPACE::internal::exit(2);
    int cstatus = 0;
    if (LIBC_NAMESPACE::waitpid(cpid, &cstatus, 0) != cpid ||
        !WIFEXITED(cstatus) || WEXITSTATUS(cstatus) != 0)
      LIBC_NAMESPACE::internal::exit(3);
    if (LIBC_NAMESPACE::is_single_threaded())
      LIBC_NAMESPACE::internal::exit(4);
    if (child_saw_st.load(LIBC_NAMESPACE::cpp::MemoryOrder::ACQUIRE) != 0)
      LIBC_NAMESPACE::internal::exit(5);
    LIBC_NAMESPACE::internal::exit(0);
  }

  int status = 0;
  ASSERT_EQ(LIBC_NAMESPACE::waitpid(pid, &status, 0), pid);
  ASSERT_TRUE(WIFEXITED(status));
  ASSERT_EQ(WEXITSTATUS(status), 0);
  ASSERT_TRUE(LIBC_NAMESPACE::is_single_threaded());
}
#endif // LIBC_TEST_UNDER_EMULATOR

static void *first_thread_worker(void *arg) {
  auto *state = static_cast<FirstThreadTransitionState *>(arg);
  state->child_saw_tcb = LIBC_NAMESPACE::has_libc_tcb();
  state->child_saw_single_threaded = LIBC_NAMESPACE::is_single_threaded();
  state->child_tid_matched = (LIBC_NAMESPACE::internal::gettid() ==
                              LIBC_NAMESPACE::linux_syscalls::gettid());
  state->child_started.store(1, LIBC_NAMESPACE::cpp::MemoryOrder::RELEASE);

  // Acquire the mutex that was originally locked while single-threaded.
  state->mutex.lock(LIBC_NAMESPACE::cpp::nullopt, /*is_shared=*/false,
                    /*spin_count=*/0);
  state->observed_payload = state->payload;
  state->payload = 99;
  state->child_acquired.store(1, LIBC_NAMESPACE::cpp::MemoryOrder::RELEASE);
  state->mutex.unlock();
  return nullptr;
}

static void check_first_pthread_create_transition() {
  ASSERT_TRUE(LIBC_NAMESPACE::is_single_threaded());

  FirstThreadTransitionState state;
  // Lock in single-threaded mode and hold across the very first pthread_create.
  ASSERT_TRUE(state.mutex.lock());
  state.payload = 42;

  pthread_t worker;
  ASSERT_EQ(LIBC_NAMESPACE::pthread_create(&worker, nullptr,
                                           first_thread_worker, &state),
            0);

  // Single-threaded flag must already be cleared in the parent.
  ASSERT_FALSE(LIBC_NAMESPACE::is_single_threaded());

  while (state.child_started.load(LIBC_NAMESPACE::cpp::MemoryOrder::ACQUIRE) ==
         0)
    LIBC_NAMESPACE::sched_yield();
  // Give the worker a chance to park on the futex in IN_CONTENTION state.
  for (int i = 0; i < 4; ++i)
    LIBC_NAMESPACE::sched_yield();
  ASSERT_EQ(
      state.child_acquired.load(LIBC_NAMESPACE::cpp::MemoryOrder::ACQUIRE), 0);

  // Unlocking after transition must wake the parked worker.
  ASSERT_TRUE(state.mutex.unlock());

  ASSERT_EQ(LIBC_NAMESPACE::pthread_join(worker, nullptr), 0);
  ASSERT_TRUE(state.child_saw_tcb);
  ASSERT_FALSE(state.child_saw_single_threaded);
  ASSERT_TRUE(state.child_tid_matched);
  ASSERT_EQ(state.observed_payload, 42);
  ASSERT_EQ(state.payload, 99);
}

static void check_post_mt_fork_stays_multithreaded() {
  ASSERT_FALSE(LIBC_NAMESPACE::is_single_threaded());
  pid_t parent_tid = LIBC_NAMESPACE::internal::gettid();
  pid_t pid = LIBC_NAMESPACE::fork();
  ASSERT_TRUE(pid >= static_cast<pid_t>(0));
  if (pid == 0) {
    // Monotonic 1 -> 0: post-MT fork child remains in multithreaded mode.
    if (!LIBC_NAMESPACE::has_libc_tcb() || LIBC_NAMESPACE::is_single_threaded())
      LIBC_NAMESPACE::internal::exit(1);
    pid_t child_tid = LIBC_NAMESPACE::linux_syscalls::gettid();
    if (child_tid == parent_tid ||
        LIBC_NAMESPACE::internal::gettid() != child_tid)
      LIBC_NAMESPACE::internal::exit(2);
    LIBC_NAMESPACE::internal::exit(0);
  }

  int status = 0;
  ASSERT_EQ(LIBC_NAMESPACE::waitpid(pid, &status, 0), pid);
  ASSERT_TRUE(WIFEXITED(status));
  ASSERT_EQ(WEXITSTATUS(status), 0);
}

static constexpr int CONTENTION_THREADS = 4;
static constexpr int CONTENTION_ITERS = 2000;

static void *contention_worker(void *arg) {
  auto *state = static_cast<ContentionState *>(arg);
  state->ready.fetch_add(1, LIBC_NAMESPACE::cpp::MemoryOrder::ACQ_REL);
  while (state->ready.load(LIBC_NAMESPACE::cpp::MemoryOrder::ACQUIRE) <
         CONTENTION_THREADS)
    LIBC_NAMESPACE::sched_yield();

  for (int i = 0; i < CONTENTION_ITERS; ++i) {
    state->mutex.lock(LIBC_NAMESPACE::cpp::nullopt, /*is_shared=*/false,
                      state->spin_count);
    ++state->count;
    if ((i & 31) == 0)
      LIBC_NAMESPACE::sched_yield();
    state->mutex.unlock();
  }
  return nullptr;
}

static void check_multithreaded_post_wake_contention() {
  constexpr unsigned SPINS[] = {0u, 100u};
  for (unsigned spin : SPINS) {
    ContentionState state;
    state.spin_count = spin;
    pthread_t threads[CONTENTION_THREADS];
    for (int i = 0; i < CONTENTION_THREADS; ++i) {
      ASSERT_EQ(LIBC_NAMESPACE::pthread_create(&threads[i], nullptr,
                                               contention_worker, &state),
                0);
    }
    for (int i = 0; i < CONTENTION_THREADS; ++i)
      ASSERT_EQ(LIBC_NAMESPACE::pthread_join(threads[i], nullptr), 0);
    ASSERT_EQ(state.count, CONTENTION_THREADS * CONTENTION_ITERS);
  }
}

TEST_MAIN() {
  check_single_threaded_startup_and_tid_cache();
  check_pre_mt_fork_and_pshared_mutex();
#ifndef LIBC_TEST_UNDER_EMULATOR
  check_clone_vm_transitions_to_multithreaded();
#endif
  check_first_pthread_create_transition();
  check_post_mt_fork_stays_multithreaded();
  check_multithreaded_post_wake_contention();
  return 0;
}
