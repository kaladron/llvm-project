//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Integration test for process-wide single-threaded tracking and RawMutex
/// single-threaded fast-path elision.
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
#include "src/__support/threads/futex_utils.h"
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

constexpr LIBC_NAMESPACE::FutexWordType FUTEX_IN_CONTENTION = 0b10;

struct FirstThreadTransitionState {
  LIBC_NAMESPACE::RawMutex mutex;
  LIBC_NAMESPACE::cpp::Atomic<int> child_started{0};
  LIBC_NAMESPACE::cpp::Atomic<int> child_acquired{0};
  int payload{0};
  bool child_saw_single_threaded{true};
  int observed_payload{0};
};

} // namespace

static void check_single_threaded_startup() {
  ASSERT_TRUE(LIBC_NAMESPACE::is_single_threaded());

  // Exercise single-threaded RawMutex fast path (including invalid unlock).
  LIBC_NAMESPACE::RawMutex mutex;
  ASSERT_TRUE(mutex.lock());
  ASSERT_FALSE(mutex.try_lock());
  ASSERT_TRUE(mutex.unlock());
  ASSERT_FALSE(mutex.unlock());
  ASSERT_TRUE(mutex.try_lock());
  ASSERT_TRUE(mutex.unlock());
}

static void check_pre_mt_fork_and_pshared_mutex() {
  struct SharedState {
    LIBC_NAMESPACE::RawMutex raw_mutex;
    pthread_mutex_t pshared_mutex;
    LIBC_NAMESPACE::cpp::Atomic<int> ready{0};
    LIBC_NAMESPACE::cpp::Atomic<int> child_acquired{0};
    LIBC_NAMESPACE::cpp::Atomic<int> start_loop{0};
    int payload{0};
    int observed_payload{0};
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
  shared->child_acquired.store(0, LIBC_NAMESPACE::cpp::MemoryOrder::RELAXED);
  shared->start_loop.store(0, LIBC_NAMESPACE::cpp::MemoryOrder::RELAXED);
  shared->payload = 0;
  shared->observed_payload = 0;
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

  // Hold both process-shared locks before fork() while single-threaded so the
  // child deterministically hits cross-process contention and wake paths.
  ASSERT_TRUE(shared->raw_mutex.lock(LIBC_NAMESPACE::cpp::nullopt,
                                     /*is_pshared=*/true));
  ASSERT_EQ(LIBC_NAMESPACE::pthread_mutex_trylock(&shared->pshared_mutex), 0);
  shared->payload = 17;

  // Best-effort race detector; the deterministic handoff above already proves
  // that unlock reaches the futex wake path while single-threaded.
  constexpr int ITERS = 100;
  pid_t pid = LIBC_NAMESPACE::fork();
  ASSERT_TRUE(pid >= static_cast<pid_t>(0));

  if (pid == 0) {
    // Child of a never-MT process remains single-threaded.
    if (!LIBC_NAMESPACE::is_single_threaded())
      LIBC_NAMESPACE::internal::exit(1);

    // Process-shared try_lock must observe the parent's lock even while ST.
    if (shared->raw_mutex.try_lock(/*is_pshared=*/true))
      LIBC_NAMESPACE::internal::exit(2);
    if (LIBC_NAMESPACE::pthread_mutex_trylock(&shared->pshared_mutex) != EBUSY)
      LIBC_NAMESPACE::internal::exit(3);

    shared->ready.store(1, LIBC_NAMESPACE::cpp::MemoryOrder::RELEASE);

    // Park on the process-shared futex so the parent observes IN_CONTENTION
    // and exercises wake(/*is_pshared=*/true) while single-threaded.
    shared->raw_mutex.lock(LIBC_NAMESPACE::cpp::nullopt, /*is_pshared=*/true,
                           /*spin_count=*/0);
    shared->observed_payload = shared->payload;
    shared->payload = 31;
    shared->child_acquired.store(1, LIBC_NAMESPACE::cpp::MemoryOrder::RELEASE);
    shared->raw_mutex.unlock(/*is_pshared=*/true);

    while (shared->start_loop.load(LIBC_NAMESPACE::cpp::MemoryOrder::ACQUIRE) ==
           0)
      LIBC_NAMESPACE::sched_yield();

    for (int i = 0; i < ITERS; ++i) {
      if ((i & 1) == 0) {
        while (!shared->raw_mutex.try_lock(/*is_pshared=*/true))
          LIBC_NAMESPACE::sched_yield();
      } else {
        shared->raw_mutex.lock(LIBC_NAMESPACE::cpp::nullopt,
                               /*is_pshared=*/true, /*spin_count=*/0);
      }
      ++shared->raw_count;
      shared->raw_mutex.unlock(/*is_pshared=*/true);

      int rc;
      while ((rc = LIBC_NAMESPACE::pthread_mutex_trylock(
                  &shared->pshared_mutex)) == EBUSY)
        LIBC_NAMESPACE::sched_yield();
      if (rc != 0)
        LIBC_NAMESPACE::internal::exit(4);
      ++shared->pthread_count;
      if (LIBC_NAMESPACE::pthread_mutex_unlock(&shared->pshared_mutex) != 0)
        LIBC_NAMESPACE::internal::exit(5);
    }
    LIBC_NAMESPACE::internal::exit(0);
  }

  while (shared->ready.load(LIBC_NAMESPACE::cpp::MemoryOrder::ACQUIRE) == 0)
    LIBC_NAMESPACE::sched_yield();

  // Wait until the child marks the shared futex word IN_CONTENTION so unlock()
  // deterministically takes the atomic cross-process wake path while ST.
  while (shared->raw_mutex.get_raw_futex().load(
             LIBC_NAMESPACE::cpp::MemoryOrder::RELAXED) != FUTEX_IN_CONTENTION)
    LIBC_NAMESPACE::sched_yield();
  ASSERT_EQ(
      shared->child_acquired.load(LIBC_NAMESPACE::cpp::MemoryOrder::ACQUIRE),
      0);

  ASSERT_TRUE(shared->raw_mutex.unlock(/*is_pshared=*/true));
  ASSERT_EQ(LIBC_NAMESPACE::pthread_mutex_unlock(&shared->pshared_mutex), 0);

  while (shared->child_acquired.load(
             LIBC_NAMESPACE::cpp::MemoryOrder::ACQUIRE) == 0)
    LIBC_NAMESPACE::sched_yield();
  shared->start_loop.store(1, LIBC_NAMESPACE::cpp::MemoryOrder::RELEASE);

  for (int i = 0; i < ITERS; ++i) {
    if ((i & 1) == 0) {
      shared->raw_mutex.lock(LIBC_NAMESPACE::cpp::nullopt, /*is_pshared=*/true,
                             /*spin_count=*/0);
    } else {
      while (!shared->raw_mutex.try_lock(/*is_pshared=*/true))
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
  ASSERT_EQ(shared->observed_payload, 17);
  ASSERT_EQ(shared->payload, 31);
  ASSERT_EQ(shared->raw_count, 2 * ITERS);
  ASSERT_EQ(shared->pthread_count, 2 * ITERS);
  ASSERT_TRUE(LIBC_NAMESPACE::is_single_threaded());
}

// QEMU user-mode does not support CLONE_VFORK with a caller-supplied stack.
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
  state->child_saw_single_threaded = LIBC_NAMESPACE::is_single_threaded();
  state->child_started.store(1, LIBC_NAMESPACE::cpp::MemoryOrder::RELEASE);

  // Acquire the mutex that was originally locked while single-threaded.
  state->mutex.lock(LIBC_NAMESPACE::cpp::nullopt, /*is_pshared=*/false,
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

  // Wait until the worker marks the futex word IN_CONTENTION so unlock()
  // deterministically takes the atomic exchange and wake path.
  while (state.mutex.get_raw_futex().load(
             LIBC_NAMESPACE::cpp::MemoryOrder::RELAXED) != FUTEX_IN_CONTENTION)
    LIBC_NAMESPACE::sched_yield();
  ASSERT_EQ(
      state.child_acquired.load(LIBC_NAMESPACE::cpp::MemoryOrder::ACQUIRE), 0);

  // Unlocking after transition must wake the parked worker.
  ASSERT_TRUE(state.mutex.unlock());

  ASSERT_EQ(LIBC_NAMESPACE::pthread_join(worker, nullptr), 0);
  ASSERT_FALSE(state.child_saw_single_threaded);
  ASSERT_EQ(state.observed_payload, 42);
  ASSERT_EQ(state.payload, 99);
}

static void *second_thread_worker(void *arg) {
  auto *saw_st = static_cast<bool *>(arg);
  *saw_st = LIBC_NAMESPACE::is_single_threaded();
  return nullptr;
}

static void check_subsequent_pthread_create_stays_multithreaded() {
  ASSERT_FALSE(LIBC_NAMESPACE::is_single_threaded());

  bool child_saw_st = true;
  pthread_t worker;
  ASSERT_EQ(LIBC_NAMESPACE::pthread_create(&worker, nullptr,
                                           second_thread_worker, &child_saw_st),
            0);
  ASSERT_EQ(LIBC_NAMESPACE::pthread_join(worker, nullptr), 0);
  ASSERT_FALSE(child_saw_st);
  ASSERT_FALSE(LIBC_NAMESPACE::is_single_threaded());

  // Exercise multithreaded non-pshared RawMutex fast path.
  LIBC_NAMESPACE::RawMutex mutex;
  ASSERT_TRUE(mutex.try_lock());
  ASSERT_FALSE(mutex.try_lock());
  ASSERT_TRUE(mutex.unlock());
}

static void check_post_mt_fork_stays_multithreaded() {
  ASSERT_FALSE(LIBC_NAMESPACE::is_single_threaded());
  pid_t pid = LIBC_NAMESPACE::fork();
  ASSERT_TRUE(pid >= static_cast<pid_t>(0));
  if (pid == 0) {
    // Monotonic 1 -> 0: post-MT fork child remains in multithreaded mode.
    if (LIBC_NAMESPACE::is_single_threaded())
      LIBC_NAMESPACE::internal::exit(1);
    LIBC_NAMESPACE::internal::exit(0);
  }

  int status = 0;
  ASSERT_EQ(LIBC_NAMESPACE::waitpid(pid, &status, 0), pid);
  ASSERT_TRUE(WIFEXITED(status));
  ASSERT_EQ(WEXITSTATUS(status), 0);
}

TEST_MAIN() {
  check_single_threaded_startup();
  check_pre_mt_fork_and_pshared_mutex();
#ifndef LIBC_TEST_UNDER_EMULATOR
  check_clone_vm_transitions_to_multithreaded();
#endif
  check_first_pthread_create_transition();
  check_subsequent_pthread_create_stays_multithreaded();
  check_post_mt_fork_stays_multithreaded();
  return 0;
}
