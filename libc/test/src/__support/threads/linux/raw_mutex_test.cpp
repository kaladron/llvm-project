//===-- Unittests for Linux's RawMutex ------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "hdr/errno_macros.h"
#include "hdr/signal_macros.h"
#include "hdr/sys_mman_macros.h"
#include "hdr/sys_wait_macros.h"
#include "hdr/time_macros.h"
#include "hdr/types/pid_t.h"
#include "hdr/types/struct_timespec.h"
#include "src/__support/CPP/atomic.h"
#include "src/__support/CPP/optional.h"
#include "src/__support/CPP/scope.h"
#include "src/__support/OSUtil/exit.h"
#include "src/__support/OSUtil/linux/syscall_wrappers/wait4.h"
#include "src/__support/OSUtil/syscall.h"
#include "src/__support/threads/raw_mutex.h"
#include "src/__support/threads/sleep.h"
#include "src/__support/time/abs_timeout.h"
#include "src/__support/time/clock_gettime.h"
#include "src/sys/mman/mmap.h"
#include "src/sys/mman/munmap.h"
#include "test/UnitTest/Test.h"
#include <sys/syscall.h>

TEST(LlvmLibcSupportThreadsRawMutexTest, SmokeTest) {
  LIBC_NAMESPACE::RawMutex mutex;
  ASSERT_TRUE(mutex.lock());
  ASSERT_TRUE(mutex.unlock());
  ASSERT_TRUE(mutex.try_lock());
  ASSERT_FALSE(mutex.try_lock());
  ASSERT_TRUE(mutex.unlock());
  ASSERT_FALSE(mutex.unlock());
}

TEST(LlvmLibcSupportThreadsRawMutexTest, Timeout) {
  LIBC_NAMESPACE::RawMutex mutex;
  ASSERT_TRUE(mutex.lock());
  timespec ts;
  LIBC_NAMESPACE::internal::clock_gettime(CLOCK_MONOTONIC, &ts);
  ts.tv_sec += 1;
  // Timeout will be respected when deadlock happens.
  auto timeout = LIBC_NAMESPACE::internal::AbsTimeout::from_timespec(ts, false);
  ASSERT_TRUE(timeout.has_value());
  // The following will timeout
  ASSERT_FALSE(mutex.lock(*timeout));
  ASSERT_TRUE(mutex.unlock());
  // Test that the mutex works after the timeout.
  ASSERT_TRUE(mutex.lock());
  ASSERT_TRUE(mutex.unlock());
  // If a lock can be acquired directly, expired timeout will not count.
  // Notice that the timeout is already reached during preivous deadlock.
  ASSERT_TRUE(mutex.lock(*timeout));
  ASSERT_TRUE(mutex.unlock());
}

TEST(LlvmLibcSupportThreadsRawMutexTest, PSharedLock) {
  struct SharedData {
    LIBC_NAMESPACE::RawMutex mutex;
    LIBC_NAMESPACE::cpp::Atomic<size_t> finished;
    int data;
  };
  void *addr =
      LIBC_NAMESPACE::mmap(nullptr, sizeof(SharedData), PROT_READ | PROT_WRITE,
                           MAP_ANONYMOUS | MAP_SHARED, -1, 0);
  ASSERT_NE(addr, MAP_FAILED);
  auto *shared = reinterpret_cast<SharedData *>(addr);
  shared->data = 0;
  LIBC_NAMESPACE::RawMutex::init(&shared->mutex);
  // Avoid pull in our own implementation of pthread_t.
#ifdef SYS_fork
  long pid = LIBC_NAMESPACE::syscall_impl<long>(SYS_fork);
#elif defined(SYS_clone)
  long pid = LIBC_NAMESPACE::syscall_impl<long>(SYS_clone, SIGCHLD, 0);
#endif
  for (int i = 0; i < 10000; ++i) {
    shared->mutex.lock(LIBC_NAMESPACE::cpp::nullopt, true);
    shared->data++;
    shared->mutex.unlock(true);
  }
  // Mark the thread as finished.
  shared->finished.fetch_add(1);
  // let the child exit early to avoid output pollution
  if (pid == 0)
    LIBC_NAMESPACE::internal::exit(0);
  while (shared->finished.load() != 2)
    LIBC_NAMESPACE::sleep_briefly();
  ASSERT_EQ(shared->data, 20000);
  LIBC_NAMESPACE::munmap(addr, sizeof(SharedData));
}

// Expired timeout under continuous lock/unlock contention must return promptly
// rather than spinning forever on EAGAIN or stolen wakeups without observing
// ETIMEDOUT.
namespace {

LIBC_NAMESPACE::ErrorOr<pid_t> wait_child_pid(pid_t pid, int *status) {
  auto res = LIBC_NAMESPACE::linux_syscalls::wait4(pid, status, 0, nullptr);
  while (!res.has_value() && res.error() == EINTR)
    res = LIBC_NAMESPACE::linux_syscalls::wait4(pid, status, 0, nullptr);
  return res;
}

} // namespace

TEST(LlvmLibcSupportThreadsRawMutexTest, ExpiredTimeoutUnderContention) {
  // Without the post-wakeup deadline re-check, a timed lock with an expired
  // deadline either livelocks (hangs) under contention or spins until it
  // acquires without ever reporting a timeout (timeouts == 0).
  struct SharedData {
    LIBC_NAMESPACE::RawMutex mutex;
    LIBC_NAMESPACE::cpp::Atomic<int> started{0};
    LIBC_NAMESPACE::cpp::Atomic<int> stop{0};
  };
  void *addr =
      LIBC_NAMESPACE::mmap(nullptr, sizeof(SharedData), PROT_READ | PROT_WRITE,
                           MAP_ANONYMOUS | MAP_SHARED, -1, 0);
  ASSERT_NE(addr, MAP_FAILED);
  LIBC_NAMESPACE::cpp::scope_exit unmap_guard(
      [addr]() { LIBC_NAMESPACE::munmap(addr, sizeof(SharedData)); });
  auto *shared = reinterpret_cast<SharedData *>(addr);
  LIBC_NAMESPACE::RawMutex::init(&shared->mutex);
  shared->started.store(0, LIBC_NAMESPACE::cpp::MemoryOrder::RELAXED);
  shared->stop.store(0, LIBC_NAMESPACE::cpp::MemoryOrder::RELAXED);

#ifdef SYS_fork
  long pid = LIBC_NAMESPACE::syscall_impl<long>(SYS_fork);
#elif defined(SYS_clone)
  long pid = LIBC_NAMESPACE::syscall_impl<long>(SYS_clone, SIGCHLD, 0);
#endif
  ASSERT_GE(pid, 0L);
  if (pid == 0) {
    shared->mutex.lock(LIBC_NAMESPACE::cpp::nullopt, /*is_pshared=*/true);
    shared->started.store(1, LIBC_NAMESPACE::cpp::MemoryOrder::RELEASE);
    while (shared->stop.load(LIBC_NAMESPACE::cpp::MemoryOrder::ACQUIRE) == 0) {
      for (int k = 0; k < 8; ++k)
        LIBC_NAMESPACE::sleep_briefly();
      shared->mutex.unlock(/*is_pshared=*/true);
      shared->mutex.lock(LIBC_NAMESPACE::cpp::nullopt, /*is_pshared=*/true);
    }
    shared->mutex.unlock(/*is_pshared=*/true);
    LIBC_NAMESPACE::internal::exit(0);
  }

  bool child_reaped = false;
  LIBC_NAMESPACE::cpp::scope_exit reap_child([&]() {
    if (!child_reaped) {
      shared->stop.store(1, LIBC_NAMESPACE::cpp::MemoryOrder::RELEASE);
      int ignored = -1;
      (void)wait_child_pid(static_cast<pid_t>(pid), &ignored);
    }
  });

  while (shared->started.load(LIBC_NAMESPACE::cpp::MemoryOrder::ACQUIRE) == 0)
    LIBC_NAMESPACE::sleep_briefly();

  auto expired = LIBC_NAMESPACE::internal::AbsTimeout::from_timespec(
      timespec{0, 0}, /*realtime=*/false);
  ASSERT_TRUE(expired.has_value());

  // Use spin_count = 0 so contended calls enter lock_slow()'s futex wait path
  // directly instead of acquiring during the initial spin while the child holds
  // the lock briefly.
  int timeouts = 0;
  for (int i = 0; i < 200; ++i) {
    if (shared->mutex.lock(*expired, /*is_pshared=*/true, /*spin_count=*/0)) {
      ASSERT_TRUE(shared->mutex.unlock(/*is_pshared=*/true));
      LIBC_NAMESPACE::yield_thread();
    } else {
      ++timeouts;
    }
  }
  EXPECT_GT(timeouts, 0);

  // A future deadline under the same contention must still acquire cleanly.
  timespec future_ts{};
  ASSERT_TRUE(
      LIBC_NAMESPACE::internal::clock_gettime(CLOCK_MONOTONIC, &future_ts)
          .has_value());
  future_ts.tv_sec += 5;
  auto future = LIBC_NAMESPACE::internal::AbsTimeout::from_timespec(
      future_ts, /*realtime=*/false);
  ASSERT_TRUE(future.has_value());
  for (int i = 0; i < 200; ++i) {
    ASSERT_TRUE(shared->mutex.lock(*future, /*is_pshared=*/true));
    ASSERT_TRUE(shared->mutex.unlock(/*is_pshared=*/true));
    LIBC_NAMESPACE::yield_thread();
  }

  shared->stop.store(1, LIBC_NAMESPACE::cpp::MemoryOrder::RELEASE);
  int status = -1;
  auto waited = wait_child_pid(static_cast<pid_t>(pid), &status);
  child_reaped = true;
  ASSERT_TRUE(waited.has_value());
  ASSERT_EQ(waited.value(), static_cast<pid_t>(pid));
  ASSERT_EQ(WTERMSIG(status), 0);
  ASSERT_EQ(WEXITSTATUS(status), 0);
  ASSERT_TRUE(shared->mutex.try_lock(/*is_pshared=*/true));
  ASSERT_TRUE(shared->mutex.unlock(/*is_pshared=*/true));
}
