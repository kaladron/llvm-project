//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Integration tests for pthread_once.
///
//===----------------------------------------------------------------------===//

#include "hdr/stdint_proxy.h" // uintptr_t
#include "hdr/types/struct___pthread_cleanup_frame.h"
#include "src/__support/CPP/atomic.h"
#include "src/__support/threads/callonce.h"
#include "src/pthread/__pthread_cleanup_pop.h"
#include "src/pthread/__pthread_cleanup_push.h"
#include "src/pthread/pthread_create.h"
#include "src/pthread/pthread_exit.h"
#include "src/pthread/pthread_join.h"
#include "src/pthread/pthread_mutex_destroy.h"
#include "src/pthread/pthread_mutex_init.h"
#include "src/pthread/pthread_mutex_lock.h"
#include "src/pthread/pthread_mutex_unlock.h"
#include "src/pthread/pthread_once.h"
#include "test/IntegrationTest/test.h"
#include "test/integration/src/__support/threads/thread_test_support.h"

#include <pthread.h>

static LIBC_NAMESPACE::CallOnceFlag *as_callonce_flag(pthread_once_t *flag) {
  return reinterpret_cast<LIBC_NAMESPACE::CallOnceFlag *>(flag);
}

static constexpr unsigned int NUM_THREADS = 5;
static LIBC_NAMESPACE::cpp::Atomic<unsigned int> thread_count;

static unsigned int call_count;
static void pthread_once_func() { ++call_count; }

static void *func(void *) {
  static pthread_once_t flag = PTHREAD_ONCE_INIT;
  ASSERT_EQ(LIBC_NAMESPACE::pthread_once(&flag, pthread_once_func), 0);
  ASSERT_EQ(call_count, 1U);

  thread_count.fetch_add(1);

  return nullptr;
}

void call_from_5_threads() {
  // Ensure the call count and thread count are 0 to begin with.
  call_count = 0;
  thread_count = 0;

  pthread_t threads[NUM_THREADS];
  for (unsigned int i = 0; i < NUM_THREADS; ++i) {
    ASSERT_EQ(
        LIBC_NAMESPACE::pthread_create(threads + i, nullptr, func, nullptr), 0);
  }

  for (unsigned int i = 0; i < NUM_THREADS; ++i) {
    void *retval;
    ASSERT_EQ(LIBC_NAMESPACE::pthread_join(threads[i], &retval), 0);
    ASSERT_EQ(retval, nullptr);
  }

  ASSERT_EQ(thread_count.load(LIBC_NAMESPACE::cpp::MemoryOrder::ACQUIRE), 5U);
  ASSERT_EQ(call_count, 1U);
}

static pthread_once_t sync_flag = PTHREAD_ONCE_INIT;
static pthread_mutex_t once_func_blocker;
static unsigned int synced_value;
static void blocking_once_func() {
  LIBC_NAMESPACE::pthread_mutex_lock(&once_func_blocker);
  synced_value = 42U;
  LIBC_NAMESPACE::pthread_mutex_unlock(&once_func_blocker);
}

static LIBC_NAMESPACE::cpp::Atomic<unsigned int> start_count;
static LIBC_NAMESPACE::cpp::Atomic<unsigned int> done_count;
static void *once_func_caller(void *) {
  start_count.fetch_add(1);
  ASSERT_EQ(LIBC_NAMESPACE::pthread_once(&sync_flag, blocking_once_func), 0);
  ASSERT_EQ(synced_value, 42U);
  done_count.fetch_add(1);
  return nullptr;
}

// Verify pthread_once callers wait until the initialiser completes and observe
// its writes.  Deterministic kernel FUTEX_WAIT parking and spurious-wake
// resilience are verified in
// libc/test/integration/src/__support/threads/callonce_spurious_wake_test.cpp.
void test_synchronization() {
  synced_value = 0U;
  start_count = 0;
  done_count = 0;

  ASSERT_EQ(LIBC_NAMESPACE::pthread_mutex_init(&once_func_blocker, nullptr), 0);
  // Lock the blocking mutex so that the once func blocks.
  ASSERT_EQ(LIBC_NAMESPACE::pthread_mutex_lock(&once_func_blocker), 0);

  pthread_t t1, t2, t3;
  ASSERT_EQ(
      LIBC_NAMESPACE::pthread_create(&t1, nullptr, once_func_caller, nullptr),
      0);
  ASSERT_EQ(
      LIBC_NAMESPACE::pthread_create(&t2, nullptr, once_func_caller, nullptr),
      0);

  // Wait until one thread owns START and the second transitions it to WAITING.
  LIBC_NAMESPACE::testing::wait_until_eq(
      *as_callonce_flag(&sync_flag), LIBC_NAMESPACE::callonce_impl::WAITING);

  // Launch a third caller while once_func_blocker is still held to contend
  // against the already-WAITING flag.
  ASSERT_EQ(
      LIBC_NAMESPACE::pthread_create(&t3, nullptr, once_func_caller, nullptr),
      0);
  LIBC_NAMESPACE::testing::wait_until_eq(start_count, 3U);

  // Since the once func is blocked, the threads should not be done yet.
  ASSERT_EQ(done_count.load(LIBC_NAMESPACE::cpp::MemoryOrder::ACQUIRE), 0U);

  // Unlock the blocking mutex so the callback finishes and wakes all waiters.
  ASSERT_EQ(LIBC_NAMESPACE::pthread_mutex_unlock(&once_func_blocker), 0);

  void *retval;
  ASSERT_EQ(LIBC_NAMESPACE::pthread_join(t1, &retval), 0);
  ASSERT_EQ(retval, nullptr);
  ASSERT_EQ(LIBC_NAMESPACE::pthread_join(t2, &retval), 0);
  ASSERT_EQ(retval, nullptr);
  ASSERT_EQ(LIBC_NAMESPACE::pthread_join(t3, &retval), 0);
  ASSERT_EQ(retval, nullptr);

  ASSERT_EQ(done_count.load(LIBC_NAMESPACE::cpp::MemoryOrder::ACQUIRE), 3U);

  LIBC_NAMESPACE::pthread_mutex_destroy(&once_func_blocker);
}

// Verify pthread_once wires CleanupCallOnceGuard so pthread_exit inside
// init_routine resets the flag and wakes a waiter that moved the flag to
// WAITING.  Detailed protocol recovery tests live in
// libc/test/integration/src/__support/threads/.
static struct {
  pthread_once_t flag = PTHREAD_ONCE_INIT;
  LIBC_NAMESPACE::cpp::Atomic<unsigned int> attempts{0U};
  LIBC_NAMESPACE::cpp::Atomic<unsigned int> done{0U};
  LIBC_NAMESPACE::testing::Event in_init;
  LIBC_NAMESPACE::testing::Event allow_exit;
} exit_state;

static void exiting_once_func() {
  if (exit_state.attempts.fetch_add(
          1U, LIBC_NAMESPACE::cpp::MemoryOrder::ACQ_REL) == 0U) {
    exit_state.in_init.signal();
    exit_state.allow_exit.wait();
    LIBC_NAMESPACE::pthread_exit(reinterpret_cast<void *>(0x1234));
  }
  exit_state.done.fetch_add(1U, LIBC_NAMESPACE::cpp::MemoryOrder::ACQ_REL);
}

static void *exiting_caller(void *) {
  ASSERT_EQ(LIBC_NAMESPACE::pthread_once(&exit_state.flag, exiting_once_func),
            0);
  return reinterpret_cast<void *>(0x5678);
}

static void test_pthread_exit_in_init_wakes_waiter() {
  pthread_t t1, t2;
  ASSERT_EQ(
      LIBC_NAMESPACE::pthread_create(&t1, nullptr, exiting_caller, nullptr), 0);
  exit_state.in_init.wait();

  ASSERT_EQ(
      LIBC_NAMESPACE::pthread_create(&t2, nullptr, exiting_caller, nullptr), 0);
  LIBC_NAMESPACE::testing::wait_until_eq(
      *as_callonce_flag(&exit_state.flag),
      LIBC_NAMESPACE::callonce_impl::WAITING);

  exit_state.allow_exit.signal();

  void *r1 = nullptr;
  void *r2 = nullptr;
  ASSERT_EQ(LIBC_NAMESPACE::pthread_join(t1, &r1), 0);
  ASSERT_EQ(reinterpret_cast<uintptr_t>(r1), static_cast<uintptr_t>(0x1234));
  ASSERT_EQ(LIBC_NAMESPACE::pthread_join(t2, &r2), 0);
  ASSERT_EQ(reinterpret_cast<uintptr_t>(r2), static_cast<uintptr_t>(0x5678));
  ASSERT_EQ(exit_state.attempts.load(LIBC_NAMESPACE::cpp::MemoryOrder::ACQUIRE),
            2U);
  ASSERT_EQ(exit_state.done.load(LIBC_NAMESPACE::cpp::MemoryOrder::ACQUIRE),
            1U);

  // Fast path must not re-run the callback once FINISH is published.
  ASSERT_EQ(LIBC_NAMESPACE::pthread_once(&exit_state.flag, exiting_once_func),
            0);
  ASSERT_EQ(exit_state.attempts.load(LIBC_NAMESPACE::cpp::MemoryOrder::ACQUIRE),
            2U);
  ASSERT_EQ(exit_state.done.load(LIBC_NAMESPACE::cpp::MemoryOrder::ACQUIRE),
            1U);
}

// Verify user cleanup handlers pushed inside init_routine run in LIFO order
// before CleanupCallOnceGuard resets the flag and wakes a waiter that moved
// the flag to WAITING, and that balanced push/pop on normal return preserves
// CleanupCallOnceGuard's frame.
static struct {
  pthread_once_t flag = PTHREAD_ONCE_INIT;
  LIBC_NAMESPACE::cpp::Atomic<unsigned int> attempts{0U};
  LIBC_NAMESPACE::cpp::Atomic<unsigned int> abort_cleanup_runs{0U};
  LIBC_NAMESPACE::cpp::Atomic<unsigned int> normal_cleanup_runs{0U};
  LIBC_NAMESPACE::cpp::Atomic<unsigned int> done{0U};
  unsigned int published_by_cleanup = 0U;
  LIBC_NAMESPACE::testing::Event in_init;
  LIBC_NAMESPACE::testing::Event allow_exit;
} cleanup_state;

static void user_abort_cleanup_handler(void *) {
  // LIFO invariant: this user handler must run while the once flag is still
  // WAITING and before CleanupCallOnceGuard resets it to allow attempt 1.
  ASSERT_EQ(as_callonce_flag(&cleanup_state.flag)
                ->load(LIBC_NAMESPACE::cpp::MemoryOrder::ACQUIRE),
            LIBC_NAMESPACE::callonce_impl::WAITING);
  ASSERT_EQ(
      cleanup_state.attempts.load(LIBC_NAMESPACE::cpp::MemoryOrder::ACQUIRE),
      1U);
  cleanup_state.published_by_cleanup = 99U;
  cleanup_state.abort_cleanup_runs.fetch_add(
      1U, LIBC_NAMESPACE::cpp::MemoryOrder::RELEASE);
}

static void user_normal_cleanup_handler(void *) {
  cleanup_state.normal_cleanup_runs.fetch_add(
      1U, LIBC_NAMESPACE::cpp::MemoryOrder::RELEASE);
}

static void cleanup_interop_once_func() {
  unsigned int attempt = cleanup_state.attempts.fetch_add(
      1U, LIBC_NAMESPACE::cpp::MemoryOrder::ACQ_REL);
  if (attempt == 0U) {
    struct __pthread_cleanup_frame frame;
    LIBC_NAMESPACE::__pthread_cleanup_push(&frame, user_abort_cleanup_handler,
                                           nullptr);
    cleanup_state.in_init.signal();
    cleanup_state.allow_exit.wait();
    LIBC_NAMESPACE::pthread_exit(reinterpret_cast<void *>(0x2345));
  }
  // User cleanup (including its non-atomic write) must happen-before retry via
  // reset_after_abort's release exchange -> retry acquire CAS.
  ASSERT_EQ(cleanup_state.published_by_cleanup, 99U);
  ASSERT_EQ(cleanup_state.abort_cleanup_runs.load(
                LIBC_NAMESPACE::cpp::MemoryOrder::ACQUIRE),
            1U);

  // Balanced push/pop on normal return must leave CleanupCallOnceGuard's frame
  // intact on top of cleanup_stack.
  struct __pthread_cleanup_frame normal_frame;
  LIBC_NAMESPACE::__pthread_cleanup_push(&normal_frame,
                                         user_normal_cleanup_handler, nullptr);
  LIBC_NAMESPACE::__pthread_cleanup_pop(1);
  ASSERT_EQ(cleanup_state.normal_cleanup_runs.load(
                LIBC_NAMESPACE::cpp::MemoryOrder::ACQUIRE),
            1U);
  cleanup_state.done.fetch_add(1U, LIBC_NAMESPACE::cpp::MemoryOrder::ACQ_REL);
}

static void *cleanup_interop_caller(void *) {
  ASSERT_EQ(LIBC_NAMESPACE::pthread_once(&cleanup_state.flag,
                                         cleanup_interop_once_func),
            0);
  return reinterpret_cast<void *>(0x6789);
}

static void test_user_cleanup_runs_before_flag_reset() {
  pthread_t t1, t2;
  ASSERT_EQ(LIBC_NAMESPACE::pthread_create(&t1, nullptr, cleanup_interop_caller,
                                           nullptr),
            0);
  cleanup_state.in_init.wait();

  ASSERT_EQ(LIBC_NAMESPACE::pthread_create(&t2, nullptr, cleanup_interop_caller,
                                           nullptr),
            0);
  LIBC_NAMESPACE::testing::wait_until_eq(
      *as_callonce_flag(&cleanup_state.flag),
      LIBC_NAMESPACE::callonce_impl::WAITING);

  cleanup_state.allow_exit.signal();

  void *r1 = nullptr;
  void *r2 = nullptr;
  ASSERT_EQ(LIBC_NAMESPACE::pthread_join(t1, &r1), 0);
  ASSERT_EQ(reinterpret_cast<uintptr_t>(r1), static_cast<uintptr_t>(0x2345));
  ASSERT_EQ(LIBC_NAMESPACE::pthread_join(t2, &r2), 0);
  ASSERT_EQ(reinterpret_cast<uintptr_t>(r2), static_cast<uintptr_t>(0x6789));
  ASSERT_EQ(cleanup_state.abort_cleanup_runs.load(
                LIBC_NAMESPACE::cpp::MemoryOrder::ACQUIRE),
            1U);
  ASSERT_EQ(cleanup_state.normal_cleanup_runs.load(
                LIBC_NAMESPACE::cpp::MemoryOrder::ACQUIRE),
            1U);
  ASSERT_EQ(
      cleanup_state.attempts.load(LIBC_NAMESPACE::cpp::MemoryOrder::ACQUIRE),
      2U);
  ASSERT_EQ(cleanup_state.done.load(LIBC_NAMESPACE::cpp::MemoryOrder::ACQUIRE),
            1U);
}

TEST_MAIN() {
  call_from_5_threads();
  test_synchronization();
  test_pthread_exit_in_init_wakes_waiter();
  test_user_cleanup_runs_before_flag_reset();
  return 0;
}
