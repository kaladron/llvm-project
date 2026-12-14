//===--- Implementation of the RawMutex class -------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
#ifndef LLVM_LIBC_SRC___SUPPORT_THREADS_RAW_MUTEX_H
#define LLVM_LIBC_SRC___SUPPORT_THREADS_RAW_MUTEX_H

#include "hdr/errno_macros.h"
#include "src/__support/CPP/atomic.h"
#include "src/__support/CPP/optional.h"
#include "src/__support/common.h"
#include "src/__support/error_or.h"
#include "src/__support/libc_assert.h"
#include "src/__support/macros/attributes.h"
#include "src/__support/macros/config.h"
#include "src/__support/macros/optimization.h"
#include "src/__support/threads/futex_utils.h"
#include "src/__support/threads/single_threaded.h"
#include "src/__support/threads/sleep.h"
#include "src/__support/time/abs_timeout.h"
#include "src/__support/time/monotonicity.h"

#ifndef LIBC_COPT_RAW_MUTEX_DEFAULT_SPIN_COUNT
#define LIBC_COPT_RAW_MUTEX_DEFAULT_SPIN_COUNT 100
#endif

namespace LIBC_NAMESPACE_DECL {
// Lock is a simple timable lock for internal usage.
// This is separated from Mutex because this one does not need to consider
// robustness and reentrancy. Also, this one has spin optimization for shorter
// critical sections.
class RawMutex {
protected:
  Futex futex;
  LIBC_INLINE_VAR static constexpr FutexWordType UNLOCKED = 0b00;
  LIBC_INLINE_VAR static constexpr FutexWordType LOCKED = 0b01;
  LIBC_INLINE_VAR static constexpr FutexWordType IN_CONTENTION = 0b10;
  friend class CndVar;

private:
  LIBC_INLINE FutexWordType spin(unsigned spin_count) {
    FutexWordType result = futex.load(cpp::MemoryOrder::RELAXED);
    // Spin until one of the following conditions is met:
    // - the mutex is unlocked
    // - the mutex is in contention
    // - the spin count reaches 0
    while (result == LOCKED && spin_count > 0u) {
      // Pause the pipeline to avoid extraneous memory operations due to
      // speculation.
      sleep_briefly();
      --spin_count;
      result = futex.load(cpp::MemoryOrder::RELAXED);
    }
    return result;
  }

  // Return true if the lock is acquired. Return false if timeout happens before
  // the lock is acquired.
  LIBC_INLINE bool lock_slow(cpp::optional<Futex::Timeout> timeout,
                             bool is_pshared, unsigned spin_count) {
    // Skip the spin loop on timed locks so already-expired or tight deadlines
    // proceed directly to timeout enforcement instead of overrunning the
    // deadline in user space.
    FutexWordType state =
        timeout ? futex.load(cpp::MemoryOrder::RELAXED) : spin(spin_count);
    // Before go into contention state, try to grab the lock.
    if (state == UNLOCKED &&
        futex.compare_exchange_strong(state, LOCKED, cpp::MemoryOrder::ACQUIRE,
                                      cpp::MemoryOrder::RELAXED))
      return true;
#ifdef LIBC_COPT_TIMEOUT_ENSURE_MONOTONICITY
    /* ADL should kick in */
    if (timeout)
      ensure_monotonicity(*timeout);
#endif
    // Try to grab the lock if it is unlocked; otherwise mark contention and
    // park until notified or timed out.
    while (state == IN_CONTENTION ||
           futex.exchange(IN_CONTENTION, cpp::MemoryOrder::ACQUIRE) !=
               UNLOCKED) {
      // Contention persists. Park the thread and wait for further notification.
      ErrorOr<FutexWaitOutcome> res =
          timeout ? futex.wait_outcome(IN_CONTENTION, timeout, is_pshared)
                  : futex.wait_untimed_outcome(IN_CONTENTION, is_pshared);
      if (!res.has_value() && res.error() == ETIMEDOUT)
        return false;
      Futex::yield_on_unexpected_error(res);

      // Avoid post-wake spinning so woken waiters claim the lock immediately
      // rather than giving new arrivals a window to steal it, while skipping a
      // redundant exchange if a spurious wakeup finds IN_CONTENTION intact.
      state = futex.load(cpp::MemoryOrder::RELAXED);
      if (state != IN_CONTENTION &&
          futex.exchange(IN_CONTENTION, cpp::MemoryOrder::ACQUIRE) == UNLOCKED)
        return true;
      if (timeout && should_stop_waiting_on_timeout(
                         res, internal::check_timeout_status(*timeout)))
        return false;
      state = IN_CONTENTION;
    }
    return true;
  }

  LIBC_INLINE void wake(bool is_pshared) { futex.wake_one(is_pshared); }

public:
  // Returns true when a timed futex wait must stop waiting because the deadline
  // expired or because clock_gettime failed without a working kernel timed
  // futex path (preventing indefinite hangs when vDSO is absent under seccomp).
  // Note: on Linux Futex::is_timed_wait_fallback_active() reflects a sticky
  // process-global latch set after any FUTEX_WAIT_BITSET EPERM/ENOSYS, so if a
  // sandboxed thread trips it and clock_gettime later fails, callers fail
  // closed conservatively.
  LIBC_INLINE static bool
  should_stop_waiting_on_timeout(const ErrorOr<FutexWaitOutcome> &res,
                                 internal::TimeoutCheck st) {
    if (st == internal::TimeoutCheck::Expired)
      return true;
    if (st != internal::TimeoutCheck::ClockFailed)
      return false;
    return Futex::is_timed_wait_fallback_active() ||
           (!res.has_value() && res.error() != EINTR) ||
           (res.has_value() && *res == FutexWaitOutcome::BlindSliceExpired);
  }
  LIBC_INLINE static void init(RawMutex *mutex) {
    mutex->futex.store(UNLOCKED);
  }
  LIBC_INLINE constexpr RawMutex() : futex(UNLOCKED) {}
  // Process-shared callers (including never-MT processes sharing a RawMutex in
  // MAP_SHARED memory across fork()) must pass |is_shared| = true so the
  // single-threaded non-atomic elision is bypassed.
  [[nodiscard]] LIBC_INLINE bool try_lock(bool is_shared = false) {
    if (!is_shared && LIBC_UNLIKELY(is_single_threaded())) {
      if (LIBC_LIKELY(futex.load(cpp::MemoryOrder::RELAXED) == UNLOCKED)) {
        futex.store(LOCKED, cpp::MemoryOrder::RELAXED);
        cpp::atomic_signal_fence(cpp::MemoryOrder::SEQ_CST);
        return true;
      }
      return false;
    }
    FutexWordType expected = UNLOCKED;
    // Use strong version since this is a one-time operation.
    return futex.compare_exchange_strong(
        expected, LOCKED, cpp::MemoryOrder::ACQUIRE, cpp::MemoryOrder::RELAXED);
  }
  LIBC_INLINE bool
  lock(cpp::optional<Futex::Timeout> timeout = cpp::nullopt,
       bool is_shared = false,
       unsigned spin_count = LIBC_COPT_RAW_MUTEX_DEFAULT_SPIN_COUNT) {
    // Timeout will not be checked if immediate lock is possible.
    if (LIBC_LIKELY(try_lock(is_shared)))
      return true;
    return lock_slow(timeout, is_shared, spin_count);
  }
  LIBC_INLINE bool unlock(bool is_pshared = false) {
    if (!is_pshared && LIBC_UNLIKELY(is_single_threaded())) {
      FutexWordType prev = futex.load(cpp::MemoryOrder::RELAXED);
      if (LIBC_LIKELY(prev == LOCKED)) {
        cpp::atomic_signal_fence(cpp::MemoryOrder::RELEASE);
        futex.store(UNLOCKED, cpp::MemoryOrder::RELAXED);
        return true;
      }
    }
    FutexWordType prev = futex.exchange(UNLOCKED, cpp::MemoryOrder::RELEASE);
    // if there is someone waiting, wake them up
    if (LIBC_UNLIKELY(prev == IN_CONTENTION))
      wake(is_pshared);
    // Detect invalid unlock operation.
    return prev != UNLOCKED;
  }
  LIBC_INLINE void static destroy([[maybe_unused]] RawMutex *lock) {
    LIBC_ASSERT(lock->futex == UNLOCKED && "Mutex destroyed while used.");
  }
  LIBC_INLINE bool is_locked() {
    return futex.load(cpp::MemoryOrder::RELAXED) != UNLOCKED;
  }
  LIBC_INLINE Futex &get_raw_futex() { return futex; }
  LIBC_INLINE void reset() { futex.store(UNLOCKED); }
};
} // namespace LIBC_NAMESPACE_DECL

#endif // LLVM_LIBC_SRC___SUPPORT_THREADS_RAW_MUTEX_H
