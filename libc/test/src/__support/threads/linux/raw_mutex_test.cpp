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
#include "src/__support/OSUtil/linux/syscall_wrappers/nanosleep.h"
#include "src/__support/OSUtil/linux/syscall_wrappers/sched_yield.h"
#include "src/__support/OSUtil/linux/syscall_wrappers/wait4.h"
#include "src/__support/OSUtil/syscall.h"
#include "src/__support/threads/raw_mutex.h"
#include "src/__support/threads/single_threaded.h"
#include "src/__support/threads/sleep.h"
#include "src/__support/time/clock_gettime.h"
#include "src/sys/mman/mmap.h"
#include "src/sys/mman/munmap.h"
#include "test/UnitTest/Test.h"

#include <linux/filter.h>
#include <linux/futex.h>
#include <linux/prctl.h>
#include <linux/seccomp.h>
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

// Expired timeout under continuous lock/unlock contention must return promptly
// (false or true on final attempt) rather than looping forever on EAGAIN /
// stolen wakes without observing ETIMEDOUT.
TEST(LlvmLibcSupportThreadsRawMutexTest, ExpiredTimeoutUnderContention) {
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
    shared->started.store(1, LIBC_NAMESPACE::cpp::MemoryOrder::RELEASE);
    while (shared->stop.load(LIBC_NAMESPACE::cpp::MemoryOrder::ACQUIRE) == 0) {
      shared->mutex.lock(LIBC_NAMESPACE::cpp::nullopt, /*is_shared=*/true);
      for (int k = 0; k < 8; ++k)
        LIBC_NAMESPACE::sleep_briefly();
      shared->mutex.unlock(/*is_pshared=*/true);
    }
    LIBC_NAMESPACE::internal::exit(0);
  }

  bool child_reaped = false;
  LIBC_NAMESPACE::cpp::scope_exit reap_child([&]() {
    if (!child_reaped) {
      shared->stop.store(1, LIBC_NAMESPACE::cpp::MemoryOrder::RELEASE);
      int ignored = -1;
      auto w = LIBC_NAMESPACE::linux_syscalls::wait4(static_cast<pid_t>(pid),
                                                     &ignored, 0, nullptr);
      while (!w.has_value() && w.error() == EINTR)
        w = LIBC_NAMESPACE::linux_syscalls::wait4(static_cast<pid_t>(pid),
                                                  &ignored, 0, nullptr);
    }
  });

  while (shared->started.load(LIBC_NAMESPACE::cpp::MemoryOrder::ACQUIRE) == 0)
    LIBC_NAMESPACE::sleep_briefly();

  timespec zero_ts{0, 0};
  auto expired =
      LIBC_NAMESPACE::internal::AbsTimeout::from_timespec(zero_ts, false);
  ASSERT_TRUE(expired.has_value());

  for (int i = 0; i < 200; ++i) {
    if (shared->mutex.lock(*expired, /*is_shared=*/true))
      ASSERT_TRUE(shared->mutex.unlock(/*is_pshared=*/true));
  }

  shared->stop.store(1, LIBC_NAMESPACE::cpp::MemoryOrder::RELEASE);
  int status = -1;
  auto waited = LIBC_NAMESPACE::linux_syscalls::wait4(static_cast<pid_t>(pid),
                                                      &status, 0, nullptr);
  while (!waited.has_value() && waited.error() == EINTR)
    waited = LIBC_NAMESPACE::linux_syscalls::wait4(static_cast<pid_t>(pid),
                                                   &status, 0, nullptr);
  child_reaped = true;
  ASSERT_TRUE(waited.has_value());
  ASSERT_EQ(waited.value(), static_cast<pid_t>(pid));
  ASSERT_TRUE(WIFEXITED(status));
  ASSERT_EQ(WEXITSTATUS(status), 0);
  ASSERT_TRUE(shared->mutex.try_lock(/*is_shared=*/true));
  ASSERT_TRUE(shared->mutex.unlock(/*is_pshared=*/true));
}

// Verify RawMutex::should_stop_waiting_on_timeout() fails closed on
// TimeoutCheck::ClockFailed for WokenByKernel and ValueChanged once
// internal::futex_wait_bitset_rejected is latched, while staying fail-open when
// FUTEX_WAIT_BITSET is still available.
TEST(LlvmLibcSupportThreadsRawMutexTest,
     ClockFailedTimeoutDecisionWithBitsetRejected) {
  using LIBC_NAMESPACE::Error;
  using LIBC_NAMESPACE::ErrorOr;
  using LIBC_NAMESPACE::FutexWaitOutcome;
  using LIBC_NAMESPACE::RawMutex;
  using LIBC_NAMESPACE::internal::TimeoutCheck;

  const int saved = LIBC_NAMESPACE::internal::futex_wait_bitset_rejected.load(
      LIBC_NAMESPACE::cpp::MemoryOrder::RELAXED);
  LIBC_NAMESPACE::cpp::scope_exit restore_latch([saved]() {
    LIBC_NAMESPACE::internal::futex_wait_bitset_rejected.store(
        saved, LIBC_NAMESPACE::cpp::MemoryOrder::RELAXED);
  });

  const ErrorOr<FutexWaitOutcome> woken(FutexWaitOutcome::WokenByKernel);
  const ErrorOr<FutexWaitOutcome> changed(FutexWaitOutcome::ValueChanged);
  const ErrorOr<FutexWaitOutcome> blind(FutexWaitOutcome::BlindSliceExpired);
  const ErrorOr<FutexWaitOutcome> eintr{Error(EINTR)};
  const ErrorOr<FutexWaitOutcome> eperm{Error(EPERM)};

  // With FUTEX_WAIT_BITSET working (latch == 0), ClockFailed stops on
  // BlindSliceExpired or non-EINTR wait errors, but stays open on
  // WokenByKernel, ValueChanged, and EINTR.
  LIBC_NAMESPACE::internal::futex_wait_bitset_rejected.store(
      0, LIBC_NAMESPACE::cpp::MemoryOrder::RELAXED);
  EXPECT_FALSE(
      RawMutex::should_stop_waiting_on_timeout(woken, TimeoutCheck::Active));
  EXPECT_TRUE(
      RawMutex::should_stop_waiting_on_timeout(woken, TimeoutCheck::Expired));
  EXPECT_FALSE(RawMutex::should_stop_waiting_on_timeout(
      woken, TimeoutCheck::ClockFailed));
  EXPECT_FALSE(RawMutex::should_stop_waiting_on_timeout(
      changed, TimeoutCheck::ClockFailed));
  EXPECT_FALSE(RawMutex::should_stop_waiting_on_timeout(
      eintr, TimeoutCheck::ClockFailed));
  EXPECT_TRUE(RawMutex::should_stop_waiting_on_timeout(
      eperm, TimeoutCheck::ClockFailed));
  EXPECT_TRUE(RawMutex::should_stop_waiting_on_timeout(
      blind, TimeoutCheck::ClockFailed));

  // Once FUTEX_WAIT_BITSET has been rejected (latch != 0), ClockFailed must
  // fail closed on WokenByKernel and ValueChanged too so sub-10 ms contention
  // cannot hang indefinitely when vDSO is absent.
  LIBC_NAMESPACE::internal::futex_wait_bitset_rejected.store(
      EPERM, LIBC_NAMESPACE::cpp::MemoryOrder::RELAXED);
  EXPECT_FALSE(
      RawMutex::should_stop_waiting_on_timeout(woken, TimeoutCheck::Active));
  EXPECT_TRUE(RawMutex::should_stop_waiting_on_timeout(
      woken, TimeoutCheck::ClockFailed));
  EXPECT_TRUE(RawMutex::should_stop_waiting_on_timeout(
      changed, TimeoutCheck::ClockFailed));
}

#if defined(__x86_64__) || defined(__aarch64__) ||                             \
    (defined(__riscv) && __riscv_xlen == 64)
// Under seccomp blocking BOTH FUTEX_WAIT_BITSET and raw SYS_clock_gettime
// (with working vDSO), RawMutex::lock() with a future deadline must time out
// promptly under sub-10 ms holder contention rather than looping forever.
TEST(LlvmLibcSupportThreadsRawMutexTest,
     DoubleBlockedSeccompSub10msContentionLiveness) {
  struct SharedData {
    LIBC_NAMESPACE::RawMutex mutex;
    LIBC_NAMESPACE::cpp::Atomic<int> holding{0};
    LIBC_NAMESPACE::cpp::Atomic<int> releases{0};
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
  shared->holding.store(0, LIBC_NAMESPACE::cpp::MemoryOrder::RELAXED);
  shared->releases.store(0, LIBC_NAMESPACE::cpp::MemoryOrder::RELAXED);
  shared->stop.store(0, LIBC_NAMESPACE::cpp::MemoryOrder::RELAXED);

#ifdef SYS_fork
  long holder_pid = LIBC_NAMESPACE::syscall_impl<long>(SYS_fork);
#elif defined(SYS_clone)
  long holder_pid = LIBC_NAMESPACE::syscall_impl<long>(SYS_clone, SIGCHLD, 0);
#endif
  ASSERT_GE(holder_pid, 0L);
  if (holder_pid == 0) {
    timespec short_hold{0, 2'000'000L};
    timespec long_hold{0, 20'000'000L};
    int cycles = 0;
    while (shared->stop.load(LIBC_NAMESPACE::cpp::MemoryOrder::ACQUIRE) == 0) {
      shared->mutex.lock(LIBC_NAMESPACE::cpp::nullopt, /*is_shared=*/true);
      shared->holding.store(1, LIBC_NAMESPACE::cpp::MemoryOrder::RELEASE);
      // Exercise sub-10 ms contention cycles across the 25 ms deadline, then
      // switch to 20 ms holds so a single-core waiter that wins every 2 ms
      // handoff still deterministically observes a contended timeout.
      const timespec &hold = cycles < 18 ? short_hold : long_hold;
      (void)LIBC_NAMESPACE::linux_syscalls::nanosleep(&hold, nullptr);
      shared->holding.store(0, LIBC_NAMESPACE::cpp::MemoryOrder::RELEASE);
      shared->mutex.unlock(/*is_pshared=*/true);
      ++cycles;
      shared->releases.fetch_add(1, LIBC_NAMESPACE::cpp::MemoryOrder::RELEASE);
    }
    LIBC_NAMESPACE::internal::exit(0);
  }

  bool holder_reaped = false;
  LIBC_NAMESPACE::cpp::scope_exit reap_holder([&]() {
    if (!holder_reaped) {
      shared->stop.store(1, LIBC_NAMESPACE::cpp::MemoryOrder::RELEASE);
      int ignored = -1;
      auto h = LIBC_NAMESPACE::linux_syscalls::wait4(
          static_cast<pid_t>(holder_pid), &ignored, 0, nullptr);
      while (!h.has_value() && h.error() == EINTR)
        h = LIBC_NAMESPACE::linux_syscalls::wait4(
            static_cast<pid_t>(holder_pid), &ignored, 0, nullptr);
    }
  });

  while (shared->releases.load(LIBC_NAMESPACE::cpp::MemoryOrder::ACQUIRE) < 3)
    LIBC_NAMESPACE::sleep_briefly();

#ifdef SYS_fork
  long waiter_pid = LIBC_NAMESPACE::syscall_impl<long>(SYS_fork);
#elif defined(SYS_clone)
  long waiter_pid = LIBC_NAMESPACE::syscall_impl<long>(SYS_clone, SIGCHLD, 0);
#endif
  ASSERT_GE(waiter_pid, 0L);
  if (waiter_pid == 0) {
    timespec now{};
    if (!LIBC_NAMESPACE::internal::clock_gettime(CLOCK_MONOTONIC, &now)
             .has_value())
      LIBC_NAMESPACE::internal::exit(10);
    now.tv_nsec += 25'000'000L;
    if (now.tv_nsec >= 1'000'000'000L) {
      now.tv_sec += 1;
      now.tv_nsec -= 1'000'000'000L;
    }
    auto dl = LIBC_NAMESPACE::internal::AbsTimeout::from_timespec(now, false);
    if (!dl.has_value())
      LIBC_NAMESPACE::internal::exit(10);

    if (LIBC_NAMESPACE::syscall_impl<long>(SYS_prctl, PR_SET_NO_NEW_PRIVS, 1L,
                                           0L, 0L, 0L) != 0)
      LIBC_NAMESPACE::internal::exit(77);
#if defined(SYS_futex_time64)
    constexpr uint32_t FUTEX_NR = static_cast<uint32_t>(SYS_futex_time64);
#else
    constexpr uint32_t FUTEX_NR = static_cast<uint32_t>(SYS_futex);
#endif
    constexpr uint32_t NR_OFF =
        static_cast<uint32_t>(__builtin_offsetof(struct seccomp_data, nr));
#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
    constexpr uint32_t OP_OFF =
        static_cast<uint32_t>(__builtin_offsetof(struct seccomp_data, args) +
                              sizeof(uint64_t) + sizeof(uint32_t));
#else
    constexpr uint32_t OP_OFF = static_cast<uint32_t>(
        __builtin_offsetof(struct seccomp_data, args) + sizeof(uint64_t));
#endif
    struct sock_filter filter[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, NR_OFF),
#ifdef SYS_clock_gettime64
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_clock_gettime64, 5, 0),
#endif
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_clock_gettime, 4, 0),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, FUTEX_NR, 0, 4),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, OP_OFF),
        BPF_STMT(BPF_ALU | BPF_AND | BPF_K,
                 static_cast<uint32_t>(FUTEX_CMD_MASK)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, FUTEX_WAIT_BITSET, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    struct sock_fprog prog = {
        static_cast<unsigned short>(sizeof(filter) / sizeof(filter[0])),
        filter,
    };
    if (LIBC_NAMESPACE::syscall_impl<long>(
            SYS_prctl, PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog, 0L, 0L) != 0)
      LIBC_NAMESPACE::internal::exit(77);

    bool saw_timeout = false;
    for (int i = 0; i < 64; ++i) {
      while (shared->holding.load(LIBC_NAMESPACE::cpp::MemoryOrder::ACQUIRE) ==
             0)
        LIBC_NAMESPACE::linux_syscalls::yield_thread();
      if (!shared->mutex.lock(*dl, /*is_shared=*/true)) {
        saw_timeout = true;
        break;
      }
      shared->mutex.unlock(/*is_pshared=*/true);
      LIBC_NAMESPACE::linux_syscalls::yield_thread();
    }
    LIBC_NAMESPACE::internal::exit(saw_timeout ? 0 : 11);
  }

  int wstatus = -1;
  auto wret = LIBC_NAMESPACE::linux_syscalls::wait4(
      static_cast<pid_t>(waiter_pid), &wstatus, 0, nullptr);
  while (!wret.has_value() && wret.error() == EINTR)
    wret = LIBC_NAMESPACE::linux_syscalls::wait4(static_cast<pid_t>(waiter_pid),
                                                 &wstatus, 0, nullptr);
  shared->stop.store(1, LIBC_NAMESPACE::cpp::MemoryOrder::RELEASE);
  int hstatus = -1;
  auto hret = LIBC_NAMESPACE::linux_syscalls::wait4(
      static_cast<pid_t>(holder_pid), &hstatus, 0, nullptr);
  while (!hret.has_value() && hret.error() == EINTR)
    hret = LIBC_NAMESPACE::linux_syscalls::wait4(static_cast<pid_t>(holder_pid),
                                                 &hstatus, 0, nullptr);
  holder_reaped = true;
  ASSERT_TRUE(hret.has_value());
  ASSERT_EQ(hret.value(), static_cast<pid_t>(holder_pid));
  ASSERT_TRUE(WIFEXITED(hstatus));
  ASSERT_EQ(WEXITSTATUS(hstatus), 0);
  ASSERT_TRUE(wret.has_value());
  ASSERT_EQ(wret.value(), static_cast<pid_t>(waiter_pid));
  ASSERT_TRUE(WIFEXITED(wstatus));
  int exit_code = WEXITSTATUS(wstatus);
  if (exit_code != 77)
    ASSERT_EQ(exit_code, 0);
}
#endif
