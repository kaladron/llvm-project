//===-- Unittests for Linux's RawMutex ------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "hdr/errno_macros.h"
#include "hdr/signal_macros.h"
#include "hdr/stdint_proxy.h"
#include "hdr/sys_mman_macros.h"
#include "hdr/sys_wait_macros.h"
#include "hdr/types/pid_t.h"
#include "include/llvm-libc-macros/linux/time-macros.h"
#include "src/__support/CPP/atomic.h"
#include "src/__support/CPP/optional.h"
#include "src/__support/CPP/scope.h"
#include "src/__support/OSUtil/exit.h"
#include "src/__support/OSUtil/linux/syscall_wrappers/wait4.h"
#include "src/__support/OSUtil/syscall.h"
#include "src/__support/threads/raw_mutex.h"
#include "src/__support/threads/single_threaded.h"
#include "src/__support/threads/sleep.h"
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

TEST(LlvmLibcSupportThreadsRawMutexTest, SingleThreadedFastPathAndTransition) {
  const uint8_t prev_single_threaded =
      LIBC_NAMESPACE::process_thread_state.single_threaded.load(
          LIBC_NAMESPACE::cpp::MemoryOrder::RELAXED);
  LIBC_NAMESPACE::cpp::scope_exit restore_state([prev_single_threaded]() {
    LIBC_NAMESPACE::process_thread_state.single_threaded.store(
        prev_single_threaded, LIBC_NAMESPACE::cpp::MemoryOrder::RELEASE);
  });

  LIBC_NAMESPACE::process_thread_state.single_threaded.store(
      1, LIBC_NAMESPACE::cpp::MemoryOrder::RELAXED);
  EXPECT_TRUE(LIBC_NAMESPACE::is_single_threaded());

  LIBC_NAMESPACE::RawMutex mutex;
  ASSERT_TRUE(mutex.lock());
  EXPECT_FALSE(mutex.try_lock());
  ASSERT_TRUE(mutex.unlock());
  EXPECT_FALSE(mutex.unlock());

  // Exercise lock -> lock_slow timeout (sets IN_CONTENTION) -> unlock atomic
  // fallback while single-threaded.
  ASSERT_TRUE(mutex.lock());
  timespec ts{};
  LIBC_NAMESPACE::internal::clock_gettime(CLOCK_MONOTONIC, &ts);
  ts.tv_nsec += 5'000'000;
  if (ts.tv_nsec >= 1'000'000'000) {
    ts.tv_sec += 1;
    ts.tv_nsec -= 1'000'000'000;
  }
  auto timeout = LIBC_NAMESPACE::internal::AbsTimeout::from_timespec(ts, false);
  ASSERT_TRUE(timeout.has_value());
  EXPECT_FALSE(mutex.lock(*timeout));
  ASSERT_TRUE(mutex.unlock());

  // Exercise single-threaded lock -> transition to multithreaded while held ->
  // multithreaded unlock.
  ASSERT_TRUE(mutex.lock());
  LIBC_NAMESPACE::mark_process_multithreaded();
  EXPECT_FALSE(LIBC_NAMESPACE::is_single_threaded());
  ASSERT_TRUE(mutex.unlock());
  ASSERT_TRUE(mutex.try_lock());
  ASSERT_TRUE(mutex.unlock());

  // Process-shared locks must still bypass single-threaded elision.
  LIBC_NAMESPACE::process_thread_state.single_threaded.store(
      1, LIBC_NAMESPACE::cpp::MemoryOrder::RELAXED);
  ASSERT_TRUE(mutex.try_lock(/*is_shared=*/true));
  EXPECT_FALSE(mutex.try_lock(/*is_shared=*/true));
  ASSERT_TRUE(mutex.unlock(/*is_pshared=*/true));
  ASSERT_TRUE(mutex.lock(LIBC_NAMESPACE::cpp::nullopt, /*is_shared=*/true));
  ASSERT_TRUE(mutex.unlock(/*is_pshared=*/true));
}

TEST(LlvmLibcSupportThreadsRawMutexTest, PSharedBypassesSingleThreadedElision) {
  struct SharedData {
    LIBC_NAMESPACE::RawMutex mutex;
    LIBC_NAMESPACE::cpp::Atomic<int> ready{0};
    int count{0};
  };
  void *addr =
      LIBC_NAMESPACE::mmap(nullptr, sizeof(SharedData), PROT_READ | PROT_WRITE,
                           MAP_ANONYMOUS | MAP_SHARED, -1, 0);
  ASSERT_NE(addr, MAP_FAILED);
  LIBC_NAMESPACE::cpp::scope_exit unmap_guard(
      [addr]() { LIBC_NAMESPACE::munmap(addr, sizeof(SharedData)); });

  auto *shared = reinterpret_cast<SharedData *>(addr);
  LIBC_NAMESPACE::RawMutex::init(&shared->mutex);
  shared->ready.store(0, LIBC_NAMESPACE::cpp::MemoryOrder::RELAXED);
  shared->count = 0;

  const uint8_t prev_single_threaded =
      LIBC_NAMESPACE::process_thread_state.single_threaded.load(
          LIBC_NAMESPACE::cpp::MemoryOrder::RELAXED);
  LIBC_NAMESPACE::cpp::scope_exit restore_state([prev_single_threaded]() {
    LIBC_NAMESPACE::process_thread_state.single_threaded.store(
        prev_single_threaded, LIBC_NAMESPACE::cpp::MemoryOrder::RELEASE);
  });
  LIBC_NAMESPACE::process_thread_state.single_threaded.store(
      1, LIBC_NAMESPACE::cpp::MemoryOrder::RELAXED);

  constexpr int ITERATIONS = 5000;
#ifdef SYS_fork
  long pid = LIBC_NAMESPACE::syscall_impl<long>(SYS_fork);
#elif defined(SYS_clone)
  long pid = LIBC_NAMESPACE::syscall_impl<long>(SYS_clone, SIGCHLD, 0);
#endif
  ASSERT_GE(pid, 0L);

  if (pid == 0) {
    shared->ready.store(1, LIBC_NAMESPACE::cpp::MemoryOrder::RELEASE);
    for (int i = 0; i < ITERATIONS; ++i) {
      if ((i & 1) == 0) {
        while (!shared->mutex.try_lock(/*is_shared=*/true))
          LIBC_NAMESPACE::sleep_briefly();
      } else {
        shared->mutex.lock(LIBC_NAMESPACE::cpp::nullopt, /*is_shared=*/true,
                           /*spin_count=*/0);
      }
      ++shared->count;
      shared->mutex.unlock(/*is_pshared=*/true);
    }
    LIBC_NAMESPACE::internal::exit(0);
  }

  while (shared->ready.load(LIBC_NAMESPACE::cpp::MemoryOrder::ACQUIRE) == 0)
    LIBC_NAMESPACE::sleep_briefly();

  for (int i = 0; i < ITERATIONS; ++i) {
    if ((i & 1) == 0) {
      shared->mutex.lock(LIBC_NAMESPACE::cpp::nullopt, /*is_shared=*/true,
                         /*spin_count=*/0);
    } else {
      while (!shared->mutex.try_lock(/*is_shared=*/true))
        LIBC_NAMESPACE::sleep_briefly();
    }
    ++shared->count;
    shared->mutex.unlock(/*is_pshared=*/true);
  }

  int status = -1;
  auto waited = LIBC_NAMESPACE::linux_syscalls::wait4(static_cast<pid_t>(pid),
                                                      &status, 0, nullptr);
  while (!waited.has_value() && waited.error() == EINTR)
    waited = LIBC_NAMESPACE::linux_syscalls::wait4(static_cast<pid_t>(pid),
                                                   &status, 0, nullptr);
  ASSERT_TRUE(waited.has_value());
  ASSERT_EQ(waited.value(), static_cast<pid_t>(pid));
  ASSERT_TRUE(WIFEXITED(status));
  ASSERT_EQ(WEXITSTATUS(status), 0);
  EXPECT_EQ(shared->count, 2 * ITERATIONS);
}
