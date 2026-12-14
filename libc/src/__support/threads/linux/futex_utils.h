//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Wrapper around a futex word.
///
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIBC_SRC___SUPPORT_THREADS_LINUX_FUTEX_UTILS_H
#define LLVM_LIBC_SRC___SUPPORT_THREADS_LINUX_FUTEX_UTILS_H

#include "hdr/errno_macros.h"
#include "hdr/stdint_proxy.h"
#include "hdr/time_macros.h"     // IWYU pragma: keep
#include "hdr/types/clockid_t.h" // IWYU pragma: keep
#include "hdr/types/struct_timespec.h"
#include "src/__support/CPP/atomic.h"
#include "src/__support/CPP/limits.h"
#include "src/__support/CPP/optional.h"
#include "src/__support/OSUtil/linux/syscall_wrappers/clock_gettime.h"
#include "src/__support/OSUtil/linux/syscall_wrappers/sched_yield.h"
#include "src/__support/OSUtil/syscall.h"
#include "src/__support/error_or.h"
#include "src/__support/macros/attributes.h"
#include "src/__support/macros/config.h"
#include "src/__support/macros/optimization.h"
#include "src/__support/threads/linux/futex_word.h"
#include "src/__support/time/abs_timeout.h"
#include <linux/futex.h>
#include <sys/syscall.h>
#if defined(SYS_futex_time64) || defined(SYS_clock_gettime64)
#include <linux/time_types.h>
#endif

namespace LIBC_NAMESPACE_DECL {

#if !defined(SYS_futex_time64) && defined(SYS_futex)
static_assert(
    sizeof(timespec::tv_nsec) == sizeof(long),
    "This legacy syscall fallback is only safe on platforms where tv_nsec "
    "matches the register size (long). It is unsafe on 32-bit platforms "
    "with 64-bit tv_nsec.");
#endif

// What wait() does when a signal handler interrupts the futex wait.
enum class FutexSigAction { Restart, Exit };

enum class FutexWaitOutcome : uint8_t {
  ValueChanged = 0,
  WokenByKernel = 1,
  // Returned when both FUTEX_WAIT_BITSET and raw SYS_clock_gettime fail (e.g.,
  // restrictive seccomp) and wait_timed_relative_fallback() actually slept a
  // bounded 10 ms relative FUTEX_WAIT slice. Distinct from errors (so callers
  // fail fast when FUTEX_WAIT itself is rejected) and from WokenByKernel (so
  // mutex callers do not mistake slice expiry for a wakeup baton).
  BlindSliceExpired = 2,
};

namespace internal {

// Process-wide latch storing the rejecting errno (EPERM or ENOSYS;
// 0 = not rejected) once FUTEX_WAIT_BITSET is rejected (e.g., restrictive
// seccomp-BPF policy) so subsequent timed waits skip FUTEX_WAIT_BITSET and go
// directly to the 1 s sliced relative FUTEX_WAIT fallback after a single probe,
// preserving CLOCK_MONOTONIC and CLOCK_REALTIME semantics while avoiding
// repeated seccomp probes and audit log spam on every contended timed wait.
LIBC_INLINE_VAR LIBC_CONSTINIT cpp::Atomic<int> futex_wait_bitset_rejected{0};

} // namespace internal

class Futex : public cpp::Atomic<FutexWordType> {
  struct FutexDeadline {
    timespec ts;

    LIBC_INLINE cpp::optional<timespec> remaining_since(timespec now) const {
      if (now.tv_sec > ts.tv_sec ||
          (now.tv_sec == ts.tv_sec && now.tv_nsec >= ts.tv_nsec)) {
        return cpp::nullopt;
      }
      using SecT = decltype(timespec::tv_sec);
      using NsecT = decltype(timespec::tv_nsec);
      constexpr SecT MAX_SEC = cpp::numeric_limits<SecT>::max();
      constexpr NsecT NS_PER_SEC = 1000000000L;
      // Guard against signed subtraction overflow if CLOCK_REALTIME is set
      // before the epoch (now.tv_sec < 0) with a saturated future deadline.
      if (now.tv_sec < 0 && ts.tv_sec > MAX_SEC + now.tv_sec)
        return timespec{MAX_SEC, NS_PER_SEC - 1};
      SecT sec = ts.tv_sec - now.tv_sec;
      NsecT nsec = ts.tv_nsec - now.tv_nsec;
      if (nsec < 0) {
        --sec;
        nsec += NS_PER_SEC;
      }
      return timespec{sec, nsec};
    }
  };

  // Uses linux_syscalls::clock_gettime rather than internal::clock_gettime to
  // avoid a dependency cycle (clock_gettime -> vdso -> linux_auxv -> callonce
  // -> linux_futex_utils).
  LIBC_INLINE static bool read_futex_clock(clockid_t clk, timespec &out) {
#if defined(SYS_clock_gettime64)
    __kernel_timespec kts{};
    if (!linux_syscalls::clock_gettime(clk, &kts).has_value())
      return false;
    using SecT = decltype(out.tv_sec);
    using NsecT = decltype(out.tv_nsec);
    constexpr NsecT NS_PER_SEC = 1000000000L;
    if constexpr (sizeof(SecT) < sizeof(kts.tv_sec)) {
      constexpr auto MAX_SEC =
          static_cast<decltype(kts.tv_sec)>(cpp::numeric_limits<SecT>::max());
      constexpr auto MIN_SEC =
          static_cast<decltype(kts.tv_sec)>(cpp::numeric_limits<SecT>::min());
      if (kts.tv_sec > MAX_SEC) {
        out.tv_sec = cpp::numeric_limits<SecT>::max();
        out.tv_nsec = NS_PER_SEC - 1;
        return true;
      }
      if (kts.tv_sec < MIN_SEC) {
        out.tv_sec = cpp::numeric_limits<SecT>::min();
        out.tv_nsec = 0;
        return true;
      }
    }
    out.tv_sec = static_cast<SecT>(kts.tv_sec);
    out.tv_nsec = static_cast<NsecT>(kts.tv_nsec);
    return true;
#else
    return linux_syscalls::clock_gettime(clk, &out).has_value();
#endif
  }

  // Single-shot relative-timeout plain FUTEX_WAIT[_PRIVATE] helper used by
  // wait_timed_relative_fallback(). Surfaces EINTR and ETIMEDOUT directly to
  // the caller so the outer deadline loop re-checks the target clock.
  template <typename SyscallFn>
  [[nodiscard]] LIBC_INLINE ErrorOr<FutexWaitOutcome>
  wait_relative_once_with_syscall(FutexWordType expected,
                                  const timespec &rel_timeout, bool is_shared,
                                  SyscallFn &&do_syscall) {
    if (this->load(cpp::MemoryOrder::RELAXED) != expected)
      return FutexWaitOutcome::ValueChanged;
    uint32_t op = is_shared ? FUTEX_WAIT : FUTEX_WAIT_PRIVATE;
    const void *timeout_ptr = nullptr;
#if defined(SYS_futex_time64)
    __kernel_timespec ts64;
    if constexpr (sizeof(timespec) == sizeof(__kernel_timespec) &&
                  sizeof(timespec::tv_sec) ==
                      sizeof(__kernel_timespec::tv_sec) &&
                  sizeof(timespec::tv_nsec) ==
                      sizeof(__kernel_timespec::tv_nsec)) {
      timeout_ptr = &rel_timeout;
    } else {
      ts64.tv_sec = rel_timeout.tv_sec;
      ts64.tv_nsec = rel_timeout.tv_nsec;
      timeout_ptr = &ts64;
    }
#else
    timespec ts = rel_timeout;
    timeout_ptr = &ts;
#endif
    int ret = do_syscall(
        /*syscall_number=*/FUTEX_SYSCALL_ID,
        /*futex_addr=*/this,
        /*op=*/op,
        /*expected=*/expected,
        /*timeout=*/timeout_ptr,
        /*ignored=*/nullptr,
        /*ignored=*/0);
    static_assert(EAGAIN == EWOULDBLOCK, "Linux expects EAGAIN == EWOULDBLOCK");
    if (ret == -EAGAIN)
      return FutexWaitOutcome::ValueChanged;
    if (ret < 0)
      return cpp::unexpected(-ret);
    return FutexWaitOutcome::WokenByKernel;
  }

  template <typename SyscallFn>
  [[nodiscard]] LIBC_INLINE ErrorOr<FutexWaitOutcome>
  wait_timed_relative_fallback(FutexWordType expected,
                               internal::AbsTimeout timeout, bool is_shared,
                               FutexSigAction sig_action,
                               SyscallFn &&do_syscall) {
    const clockid_t clk =
        timeout.is_realtime() ? CLOCK_REALTIME : CLOCK_MONOTONIC;
    const FutexDeadline deadline{timeout.get_timespec()};
    while (this->load(cpp::MemoryOrder::RELAXED) == expected) {
      timespec now{};
      if (!read_futex_clock(clk, now)) {
        // If seccomp blocks both FUTEX_WAIT_BITSET and raw SYS_clock_gettime
        // while vDSO clock_gettime still works, sleep a bounded 10 ms relative
        // FUTEX_WAIT slice (trading up to <= 10 ms deadline overshoot in this
        // double-blocked sandbox for ~0% CPU parking) and return
        // BlindSliceExpired so callers re-check the deadline via vDSO, whereas
        // actual FUTEX_WAIT failures still propagate as errors and fail fast.
        constexpr timespec BLIND_FALLBACK_SLICE{0, 10000000L};
        ErrorOr<FutexWaitOutcome> rel_res = wait_relative_once_with_syscall(
            expected, BLIND_FALLBACK_SLICE, is_shared, do_syscall);
        if (rel_res.has_value())
          return rel_res;
        if (rel_res.error() == ETIMEDOUT)
          return FutexWaitOutcome::BlindSliceExpired;
        if (rel_res.error() == EINTR) {
          if (sig_action == FutexSigAction::Exit)
            return cpp::unexpected(EINTR);
          return FutexWaitOutcome::BlindSliceExpired;
        }
        return rel_res;
      }
      cpp::optional<timespec> rem = deadline.remaining_since(now);
      if (!rem.has_value())
        return cpp::unexpected(ETIMEDOUT);
      // Cap each relative FUTEX_WAIT slice at 1 s and re-read |clk| on
      // ETIMEDOUT so CLOCK_REALTIME forward steps overshoot by at most 1 s and
      // backward steps do not cause premature ETIMEDOUT.
      timespec slice = *rem;
      if (slice.tv_sec >= 1)
        slice = timespec{1, 0};
      ErrorOr<FutexWaitOutcome> rel_res = wait_relative_once_with_syscall(
          expected, slice, is_shared, do_syscall);
      if (rel_res.has_value())
        return rel_res;
      if (rel_res.error() == ETIMEDOUT)
        continue;
      if (rel_res.error() == EINTR) {
        if (sig_action == FutexSigAction::Exit)
          return cpp::unexpected(EINTR);
        continue;
      }
      return rel_res;
    }
    return FutexWaitOutcome::ValueChanged;
  }

public:
  using Timeout = internal::AbsTimeout;
  LIBC_INLINE constexpr Futex(FutexWordType value)
      : cpp::Atomic<FutexWordType>(value) {}
  LIBC_INLINE Futex &operator=(FutexWordType value) {
    cpp::Atomic<FutexWordType>::store(value);
    return *this;
  }

  LIBC_INLINE static bool is_timed_wait_fallback_active() {
    return internal::futex_wait_bitset_rejected.load(
               cpp::MemoryOrder::RELAXED) != 0;
  }

  // Lightweight untimed FUTEX_WAIT[_PRIVATE] path that stays inline (avoiding
  // the timed fallback template in wait_outcome_with_syscall()).
  //
  // Caller contract: does NOT yield or back off on unexpected kernel/seccomp
  // errors (e.g., EPERM, ENOSYS, EINVAL). Callers that loop on this method MUST
  // handle `!res.has_value()` via Futex::yield_on_unexpected_error() or their
  // own backoff so persistent syscall errors cannot spin-starve a holder.
  template <typename SyscallFn>
  [[nodiscard]] LIBC_INLINE ErrorOr<FutexWaitOutcome>
  wait_untimed_outcome_with_syscall(FutexWordType expected, bool is_shared,
                                    FutexSigAction sig_action,
                                    SyscallFn &&do_syscall) {
    uint32_t op = is_shared ? FUTEX_WAIT : FUTEX_WAIT_PRIVATE;
    while (this->load(cpp::MemoryOrder::RELAXED) == expected) {
      int ret = do_syscall(
          /*syscall_number=*/FUTEX_SYSCALL_ID,
          /*futex_addr=*/this,
          /*op=*/op,
          /*expected=*/expected,
          /*timeout=*/nullptr,
          /*ignored=*/nullptr,
          /*ignored=*/0);
      if (ret == -EINTR) {
        if (sig_action == FutexSigAction::Exit)
          return cpp::unexpected(EINTR);
        continue;
      }
      static_assert(EAGAIN == EWOULDBLOCK,
                    "Linux expects EAGAIN == EWOULDBLOCK");
      if (ret == -EAGAIN)
        return FutexWaitOutcome::ValueChanged;
      if (ret < 0)
        return cpp::unexpected(-ret);
      return FutexWaitOutcome::WokenByKernel;
    }
    return FutexWaitOutcome::ValueChanged;
  }

  // Lightweight untimed FUTEX_WAIT[_PRIVATE] wrapper over
  // wait_untimed_outcome_with_syscall().
  // Caller contract: does NOT yield on unexpected kernel/seccomp errors;
  // looping callers MUST handle `!res.has_value()` via
  // Futex::yield_on_unexpected_error() or their own backoff.
  [[nodiscard]] LIBC_INLINE ErrorOr<FutexWaitOutcome>
  wait_untimed_outcome(FutexWordType expected, bool is_shared = false,
                       FutexSigAction sig_action = FutexSigAction::Restart) {
    return wait_untimed_outcome_with_syscall(
        expected, is_shared, sig_action,
        [](long nr, auto... args) { return syscall_impl<int>(nr, args...); });
  }

  // Full-featured futex wait supporting optional absolute timeouts and seccomp
  // FUTEX_WAIT_BITSET fallback.
  //
  // Caller contract: does NOT yield or back off on unexpected kernel/seccomp
  // errors (errors other than ETIMEDOUT / EINTR). Callers that loop on this
  // method MUST handle `!res.has_value()` via Futex::yield_on_unexpected_error
  // or their own backoff so persistent syscall errors cannot spin-starve a
  // lower-priority holder.
  template <typename SyscallFn>
  [[nodiscard]] LIBC_INLINE ErrorOr<FutexWaitOutcome>
  wait_outcome_with_syscall(FutexWordType expected,
                            cpp::optional<Timeout> timeout, bool is_shared,
                            FutexSigAction sig_action, SyscallFn &&do_syscall,
                            cpp::Atomic<int> *bitset_rejected_latch =
                                &internal::futex_wait_bitset_rejected) {
    if (!timeout.has_value()) {
      return wait_untimed_outcome_with_syscall(expected, is_shared, sig_action,
                                               do_syscall);
    }
    if (LIBC_UNLIKELY(bitset_rejected_latch != nullptr &&
                      bitset_rejected_latch->load(cpp::MemoryOrder::RELAXED) !=
                          0)) {
      return wait_timed_relative_fallback(expected, *timeout, is_shared,
                                          sig_action, do_syscall);
    }
    // Use bitset variants to enforce absolute timeout semantics.
    uint32_t op = is_shared ? FUTEX_WAIT_BITSET : FUTEX_WAIT_BITSET_PRIVATE;
    if (timeout->is_realtime())
      op |= FUTEX_CLOCK_REALTIME;

    const void *timeout_ptr = nullptr;
#if defined(SYS_futex_time64)
    __kernel_timespec ts64;
    // Pass the timespec pointer directly only when both overall size and
    // individual field widths match __kernel_timespec (on 32-bit _TIME_BITS=64
    // overlay builds, tv_nsec is 32-bit long + 4 bytes of padding).
    if constexpr (sizeof(timespec) == sizeof(__kernel_timespec) &&
                  sizeof(timespec::tv_sec) ==
                      sizeof(__kernel_timespec::tv_sec) &&
                  sizeof(timespec::tv_nsec) ==
                      sizeof(__kernel_timespec::tv_nsec)) {
      timeout_ptr = &timeout->get_timespec();
    } else {
      ts64.tv_sec = timeout->get_timespec().tv_sec;
      ts64.tv_nsec = timeout->get_timespec().tv_nsec;
      timeout_ptr = &ts64;
    }
#else
    timespec ts = timeout->get_timespec();
    timeout_ptr = &ts;
#endif

    while (this->load(cpp::MemoryOrder::RELAXED) == expected) {
      int ret = do_syscall(
          /*syscall_number=*/FUTEX_SYSCALL_ID,
          /*futex_addr=*/this,
          /*op=*/op,
          /*expected=*/expected,
          /*timeout=*/timeout_ptr,
          /*ignored=*/nullptr,
          /*bitset=*/FUTEX_BITSET_MATCH_ANY);

      // Continue waiting if interrupted, unless the caller asks to be notified;
      // otherwise return the result which should normally be 0 or -ETIMEDOUT.
      if (ret == -EINTR) {
        if (sig_action == FutexSigAction::Restart)
          continue;
        return cpp::unexpected(EINTR);
      }

      // EAGAIN and EWOULDBLOCK will be treated as a normal finish, as the value
      // has changed.
      static_assert(EAGAIN == EWOULDBLOCK,
                    "Linux expects EAGAIN == EWOULDBLOCK");
      if (ret == -EAGAIN)
        return FutexWaitOutcome::ValueChanged;

      if (ret < 0) {
        if (LIBC_UNLIKELY(ret == -EPERM || ret == -ENOSYS)) {
          if (bitset_rejected_latch != nullptr)
            bitset_rejected_latch->store(-ret, cpp::MemoryOrder::RELAXED);
          return wait_timed_relative_fallback(expected, *timeout, is_shared,
                                              sig_action, do_syscall);
        }
        return cpp::unexpected(-ret);
      }
      return FutexWaitOutcome::WokenByKernel;
    }
    return FutexWaitOutcome::ValueChanged;
  }

  // Performs a futex wait via wait_outcome_with_syscall().
  // Caller contract: does NOT yield on unexpected kernel/seccomp errors;
  // looping callers MUST handle `!res.has_value()` via
  // Futex::yield_on_unexpected_error() or their own backoff.
  [[nodiscard]] LIBC_INLINE ErrorOr<FutexWaitOutcome>
  wait_outcome(FutexWordType expected,
               cpp::optional<Timeout> timeout = cpp::nullopt,
               bool is_shared = false,
               FutexSigAction sig_action = FutexSigAction::Restart) {
    return wait_outcome_with_syscall(
        expected, timeout, is_shared, sig_action,
        [](long nr, auto... args) { return syscall_impl<int>(nr, args...); });
  }

  // Performs a futex wait and collapses FutexWaitOutcome to 0 on success.
  // Caller contract: does NOT yield on unexpected kernel/seccomp errors;
  // looping callers MUST handle `!res.has_value()` via their own backoff.
  LIBC_INLINE ErrorOr<int>
  wait(FutexWordType expected, cpp::optional<Timeout> timeout = cpp::nullopt,
       bool is_shared = false,
       FutexSigAction sig_action = FutexSigAction::Restart) {
    ErrorOr<FutexWaitOutcome> res =
        wait_outcome(expected, timeout, is_shared, sig_action);
    if (!res.has_value())
      return cpp::unexpected(res.error());
    return 0;
  }

  // Yields on persistent unexpected kernel/seccomp errors (errors other than
  // ETIMEDOUT / EINTR). Callers looping on wait_outcome() or
  // wait_untimed_outcome() without their own exponential backoff should invoke
  // this helper so persistent syscall rejections cannot spin-starve a holder.
  LIBC_INLINE static void
  yield_on_unexpected_error(const ErrorOr<FutexWaitOutcome> &res) {
    if (LIBC_UNLIKELY(!res.has_value() && res.error() != ETIMEDOUT &&
                      res.error() != EINTR)) {
      linux_syscalls::yield_thread();
    }
  }

  // Best-effort untimed wait for internal synchronization loops. Restarts on
  // -EINTR after re-checking |expected|, and yields on persistent unexpected
  // kernel/seccomp errors.
  LIBC_INLINE void wait_best_effort(FutexWordType expected,
                                    bool is_shared = false) {
    if (LIBC_UNLIKELY(
            !wait_untimed_outcome(expected, is_shared, FutexSigAction::Restart)
                 .has_value())) {
      linux_syscalls::yield_thread();
    }
  }

  LIBC_INLINE ErrorOr<int> notify_one(bool is_shared = false) {
    int ret = syscall_impl<int>(
        /*syscall_number=*/FUTEX_SYSCALL_ID,
        /*futex_addr=*/this,
        /*op=*/is_shared ? FUTEX_WAKE : FUTEX_WAKE_PRIVATE,
        /*wake_limit=*/1,
        /*ignored=*/nullptr,
        /*ignored=*/nullptr,
        /* ignored */ 0);
    if (ret < 0)
      return cpp::unexpected(-ret);
    return ret;
  }

  LIBC_INLINE void wake_one(bool is_shared = false) {
    (void)notify_one(is_shared);
  }

  LIBC_INLINE ErrorOr<int> notify_all(bool is_shared = false) {
    int ret = syscall_impl<int>(
        /*syscall_number=*/FUTEX_SYSCALL_ID,
        /*futex_addr=*/this,
        /*op=*/is_shared ? FUTEX_WAKE : FUTEX_WAKE_PRIVATE,
        /*wake_limit=*/cpp::numeric_limits<int>::max(),
        /*ignored=*/nullptr,
        /*ignored=*/nullptr,
        /*ignored=*/0);
    if (ret < 0)
      return cpp::unexpected(-ret);
    return ret;
  }

  LIBC_INLINE void wake_all(bool is_shared = false) {
    (void)notify_all(is_shared);
  }

  // Atomically store |value| and wake all waiters. Unlike store() followed by
  // notify_all(), the kernel does both while holding the futex queue lock, so
  // the caller never touches the futex after another thread can observe
  // |value|. Use this when a waiter may free the futex as soon as it sees the
  // new value. |value| is a uint8_t because FUTEX_OP_SET's operand is a
  // sign-extended 12-bit field.
  LIBC_INLINE ErrorOr<int> store_and_notify_all(uint8_t value,
                                                bool is_shared = false) {
    int ret = syscall_impl<int>(
        /*syscall_number=*/FUTEX_SYSCALL_ID,
        /*futex_addr=*/this,
        /*op=*/is_shared ? FUTEX_WAKE_OP : FUTEX_WAKE_OP_PRIVATE,
        /*wake_limit=*/cpp::numeric_limits<int>::max(),
        /*wake_limit2=*/0,
        /*futex_addr2=*/this,
        // The conditional second wake targets the same futex, which has no
        // waiters left by then.
        /*encoded_op=*/FUTEX_OP(FUTEX_OP_SET, value, FUTEX_OP_CMP_EQ, 0));
    if (ret < 0)
      return cpp::unexpected(-ret);
    return ret;
  }

  LIBC_INLINE ErrorOr<int> requeue_to(Futex &other,
                                      cpp::optional<FutexWordType> oldval,
                                      int wake_limit, int requeue_limit,
                                      bool is_shared = false) {
    int ret;
    if (oldval)
      ret = syscall_impl<int>(
          /*syscall_number=*/FUTEX_SYSCALL_ID,
          /*futex_addr=*/this,
          /*op=*/
          is_shared ? FUTEX_CMP_REQUEUE : FUTEX_CMP_REQUEUE_PRIVATE,
          /*wake_limit=*/wake_limit,
          /*requeue_limit=*/requeue_limit,
          /*requeue_addr=*/&other, *oldval);
    else
      ret = syscall_impl<int>(
          /*syscall_number=*/FUTEX_SYSCALL_ID,
          /*futex_addr=*/this,
          /*op=*/is_shared ? FUTEX_REQUEUE : FUTEX_REQUEUE_PRIVATE,
          /*wake_limit=*/wake_limit,
          /*requeue_limit=*/requeue_limit,
          /*requeue_addr=*/&other);
    if (ret < 0)
      return cpp::unexpected<int>(-ret);
    return static_cast<int>(ret);
  }
};

static_assert(__is_standard_layout(Futex),
              "Futex must be a standard layout type.");
} // namespace LIBC_NAMESPACE_DECL

#endif // LLVM_LIBC_SRC___SUPPORT_THREADS_LINUX_FUTEX_UTILS_H
