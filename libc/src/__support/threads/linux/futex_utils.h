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
#include "hdr/types/struct_timespec.h"
#include "src/__support/CPP/atomic.h"
#include "src/__support/CPP/limits.h"
#include "src/__support/CPP/optional.h"
#include "src/__support/OSUtil/syscall.h"
#include "src/__support/error_or.h"
#include "src/__support/macros/attributes.h"
#include "src/__support/macros/config.h"
#include "src/__support/macros/optimization.h"
#include "src/__support/threads/futex_wait_outcome.h"
#include "src/__support/threads/linux/futex_word.h"
#include "src/__support/threads/sleep.h"
#include "src/__support/time/abs_timeout.h"
#include <linux/futex.h>
#if defined(SYS_futex_time64)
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

struct FutexTestAccess;

class Futex : public cpp::Atomic<FutexWordType> {
  friend struct FutexTestAccess;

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
      return FutexWaitOutcome::Woken;
    }
    return FutexWaitOutcome::ValueChanged;
  }

  template <typename SyscallFn>
  [[nodiscard]] LIBC_INLINE ErrorOr<FutexWaitOutcome> wait_outcome_with_syscall(
      FutexWordType expected, cpp::optional<internal::AbsTimeout> timeout,
      bool is_shared, FutexSigAction sig_action, SyscallFn &&do_syscall) {
    if (!timeout.has_value()) {
      return wait_untimed_outcome_with_syscall(expected, is_shared, sig_action,
                                               do_syscall);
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

      // Continue waiting if interrupted unless the caller asks to be notified;
      // otherwise map the syscall result to a FutexWaitOutcome or error.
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

      if (ret < 0)
        return cpp::unexpected(-ret);
      return FutexWaitOutcome::Woken;
    }
    return FutexWaitOutcome::ValueChanged;
  }

  template <typename YieldFn>
  LIBC_INLINE static void
  yield_on_unexpected_error_with_fn(int err, YieldFn &&do_yield) {
    if (LIBC_UNLIKELY(err != ETIMEDOUT && err != EINTR))
      do_yield();
  }

  template <typename SyscallFn, typename YieldFn>
  LIBC_INLINE void
  wait_best_effort_with_hooks(FutexWordType expected, bool is_shared,
                              SyscallFn &&do_syscall, YieldFn &&do_yield) {
    if (LIBC_UNLIKELY(
            !wait_untimed_outcome_with_syscall(
                 expected, is_shared, FutexSigAction::Restart, do_syscall)
                 .has_value())) {
      do_yield();
    }
  }

public:
  using Timeout = internal::AbsTimeout;
  LIBC_INLINE constexpr Futex(FutexWordType value)
      : cpp::Atomic<FutexWordType>(value) {}
  LIBC_INLINE Futex &operator=(FutexWordType value) {
    cpp::Atomic<FutexWordType>::store(value);
    return *this;
  }

  [[nodiscard]] LIBC_INLINE ErrorOr<FutexWaitOutcome>
  wait_untimed_outcome(FutexWordType expected, bool is_shared = false,
                       FutexSigAction sig_action = FutexSigAction::Restart) {
    return wait_untimed_outcome_with_syscall(
        expected, is_shared, sig_action,
        [](long nr, auto... args) { return syscall_impl<int>(nr, args...); });
  }

  [[nodiscard]] LIBC_INLINE ErrorOr<FutexWaitOutcome>
  wait_outcome(FutexWordType expected,
               cpp::optional<Timeout> timeout = cpp::nullopt,
               bool is_shared = false,
               FutexSigAction sig_action = FutexSigAction::Restart) {
    return wait_outcome_with_syscall(
        expected, timeout, is_shared, sig_action,
        [](long nr, auto... args) { return syscall_impl<int>(nr, args...); });
  }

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
  // ETIMEDOUT and EINTR). wait_outcome(), wait_untimed_outcome(), and wait()
  // do not yield or back off on errors; looping callers without their own
  // backoff should call this helper on !res.has_value() so persistent syscall
  // rejections cannot spin-starve a holder.
  LIBC_INLINE static void yield_on_unexpected_error(int err) {
    yield_on_unexpected_error_with_fn(err, [] { yield_thread(); });
  }

  // Best-effort untimed wait for internal synchronisation loops. Restarts on
  // -EINTR after re-checking |expected|, and yields on persistent unexpected
  // kernel/seccomp errors.
  LIBC_INLINE void wait_best_effort(FutexWordType expected,
                                    bool is_shared = false) {
    wait_best_effort_with_hooks(
        expected, is_shared,
        [](long nr, auto... args) { return syscall_impl<int>(nr, args...); },
        [] { yield_thread(); });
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
