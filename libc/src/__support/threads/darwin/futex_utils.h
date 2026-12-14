//===--- Futex utils for Darwin ----------------------------------*- C++-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIBC_SRC___SUPPORT_THREADS_DARWIN_FUTEX_UTILS_H
#define LLVM_LIBC_SRC___SUPPORT_THREADS_DARWIN_FUTEX_UTILS_H

#include "hdr/errno_macros.h"
#include "hdr/stdint_proxy.h"
#include "src/__support/CPP/atomic.h"
#include "src/__support/CPP/limits.h"
#include "src/__support/CPP/optional.h"
#include "src/__support/error_or.h"
#include "src/__support/macros/attributes.h"
#include "src/__support/macros/config.h"
#include "src/__support/macros/optimization.h"
#include "src/__support/threads/futex_wait_outcome.h"
#include "src/__support/threads/sleep.h"
#include "src/__support/time/abs_timeout.h"
#include "src/__support/time/units.h"

#include <os/os_sync_wait_on_address.h>

namespace LIBC_NAMESPACE_DECL {

using FutexWordType = uint32_t;

// errno from libSystem
extern "C" int *__error(void);

class FutexErrnoProtect {
  int backup;

public:
  LIBC_INLINE FutexErrnoProtect() : backup(*__error()) { *__error() = 0; }
  LIBC_INLINE ~FutexErrnoProtect() { *__error() = backup; }
};

struct Futex : public cpp::Atomic<FutexWordType> {
  using cpp::Atomic<FutexWordType>::Atomic;
  using Timeout = internal::AbsTimeout;

  [[nodiscard]] LIBC_INLINE ErrorOr<FutexWaitOutcome>
  wait_outcome(FutexWordType val, cpp::optional<Timeout> timeout,
               bool is_shared) {
    FutexErrnoProtect protect;
    os_sync_wait_on_address_flags_t flags = OS_SYNC_WAIT_ON_ADDRESS_NONE;
    if (is_shared)
      flags = OS_SYNC_WAIT_ON_ADDRESS_SHARED;
    uint64_t tnsec = 0;
    if (timeout) {
      // FIXME: os_sync_wait_on_address_with_timeout expects a relative timeout
      // in nanoseconds on OS_CLOCK_MACH_ABSOLUTE_TIME, whereas AbsTimeout holds
      // an absolute CLOCK_REALTIME/CLOCK_MONOTONIC deadline. Converting to a
      // relative Mach timeout is a pre-existing Darwin follow-up.
      using namespace time_units;
      constexpr uint64_t MAX_U64 = cpp::numeric_limits<uint64_t>::max();
      constexpr uint64_t NS_PER_SEC = static_cast<uint64_t>(1_s_ns);
      uint64_t sec = static_cast<uint64_t>(timeout->get_timespec().tv_sec);
      uint64_t nsec = static_cast<uint64_t>(timeout->get_timespec().tv_nsec);
      if (sec > (MAX_U64 - nsec) / NS_PER_SEC)
        tnsec = MAX_U64;
      else
        tnsec = sec * NS_PER_SEC + nsec;
    }
    while (this->load(cpp::MemoryOrder::RELAXED) == val) {
      int ret = 0;
      if (timeout) {
        ret = os_sync_wait_on_address_with_timeout(
            reinterpret_cast<void *>(this), static_cast<uint64_t>(val),
            sizeof(FutexWordType), flags, OS_CLOCK_MACH_ABSOLUTE_TIME, tnsec);
      } else {
        ret = os_sync_wait_on_address(reinterpret_cast<void *>(this),
                                      static_cast<uint64_t>(val),
                                      sizeof(FutexWordType), flags);
      }
      if (ret < 0) {
        int err = *__error();
        if (err == ETIMEDOUT)
          return cpp::unexpected(ETIMEDOUT);
        // Case when os_sync returns early with an error. Retry.
        if (err == EINTR || err == EFAULT)
          continue;
        return cpp::unexpected(err);
      }
      return FutexWaitOutcome::Woken;
    }
    return FutexWaitOutcome::ValueChanged;
  }

  [[nodiscard]] LIBC_INLINE ErrorOr<FutexWaitOutcome>
  wait_untimed_outcome(FutexWordType val, bool is_shared) {
    return wait_outcome(val, cpp::nullopt, is_shared);
  }

  LIBC_INLINE ErrorOr<int>
  wait(FutexWordType val, cpp::optional<Timeout> timeout, bool is_shared) {
    ErrorOr<FutexWaitOutcome> res = wait_outcome(val, timeout, is_shared);
    if (!res.has_value())
      return cpp::unexpected(res.error());
    return 0;
  }

  // Pause briefly on unexpected os_sync_wait_on_address errors so looping
  // callers do not hot-spin; yield_thread() falls back to sleep_briefly() on
  // Darwin because no Darwin sched_yield syscall wrapper is wired here.
  LIBC_INLINE static void yield_on_unexpected_error(int err) {
    if (LIBC_UNLIKELY(err != ETIMEDOUT && err != EINTR))
      yield_thread();
  }

  LIBC_INLINE ErrorOr<int> notify_one(bool is_shared) {
    FutexErrnoProtect protect;
    os_sync_wake_by_address_flags_t flags = OS_SYNC_WAKE_BY_ADDRESS_NONE;
    if (is_shared)
      flags = OS_SYNC_WAKE_BY_ADDRESS_SHARED;
    int res = os_sync_wake_by_address_any(reinterpret_cast<void *>(this),
                                          sizeof(FutexWordType), flags);
    if (res < 0)
      return cpp::unexpected(*__error());
    return res;
  }

  LIBC_INLINE void wake_one(bool is_shared) { (void)notify_one(is_shared); }

  LIBC_INLINE ErrorOr<int> notify_all(bool is_shared) {
    FutexErrnoProtect protect;
    os_sync_wake_by_address_flags_t flags = OS_SYNC_WAKE_BY_ADDRESS_NONE;
    if (is_shared)
      flags = OS_SYNC_WAKE_BY_ADDRESS_SHARED;
    int res = os_sync_wake_by_address_all(reinterpret_cast<void *>(this),
                                          sizeof(FutexWordType), flags);
    if (res < 0)
      return cpp::unexpected(*__error());
    return res;
  }

  LIBC_INLINE ErrorOr<int> requeue_to(Futex & /*other*/,
                                      cpp::optional<FutexWordType> /*oldval*/,
                                      int /*wake_limit*/, int /*requeue_limit*/,
                                      bool /*is_shared*/ = false) {
    return cpp::unexpected(ENOSYS);
  }
};

} // namespace LIBC_NAMESPACE_DECL

#endif // LLVM_LIBC_SRC___SUPPORT_THREADS_DARWIN_FUTEX_UTILS_H
