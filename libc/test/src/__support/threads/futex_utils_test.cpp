//===-- Unittests for futex utilities ------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "hdr/errno_macros.h"
#include "src/__support/CPP/optional.h"
#include "src/__support/threads/futex_utils.h"
#include "test/UnitTest/Test.h"

#ifdef __linux__
#include "hdr/stdint_proxy.h"
#include "hdr/types/struct_timespec.h"
#include "src/__support/CPP/atomic.h"
#include "src/__support/error_or.h"
#include "src/__support/threads/futex_wait_outcome.h"
#include "src/__support/time/abs_timeout.h"
#include <linux/futex.h>
#endif

TEST(LlvmLibcSupportThreadsFutexUtilsTest, RequeueSmokeTest) {
  LIBC_NAMESPACE::Futex source(1);
  LIBC_NAMESPACE::Futex destination(2);

  auto no_requeue = source.requeue_to(destination, 1, 1, 0);
  if (no_requeue.has_value())
    ASSERT_EQ(*no_requeue, 0);
  else
    ASSERT_EQ(no_requeue.error(), ENOSYS);

  auto no_wake = source.requeue_to(destination, 1, 0, 1);
  if (no_wake.has_value())
    ASSERT_EQ(*no_wake, 0);
  else
    ASSERT_EQ(no_wake.error(), ENOSYS);

  auto cmp_mismatch = source.requeue_to(destination, 0, 0, 1);
  if (cmp_mismatch.has_value())
    ASSERT_EQ(*cmp_mismatch, 0);
  else
    ASSERT_TRUE(cmp_mismatch.error() == ENOSYS ||
                cmp_mismatch.error() == EAGAIN);
}

#ifdef __linux__
struct LIBC_NAMESPACE::FutexTestAccess {
  template <typename SyscallFn>
  static LIBC_NAMESPACE::ErrorOr<LIBC_NAMESPACE::FutexWaitOutcome>
  wait_untimed_outcome(LIBC_NAMESPACE::Futex &futex,
                       LIBC_NAMESPACE::FutexWordType expected, bool is_shared,
                       LIBC_NAMESPACE::FutexSigAction sig_action,
                       SyscallFn &&do_syscall) {
    return futex.wait_untimed_outcome_with_syscall(expected, is_shared,
                                                   sig_action, do_syscall);
  }

  template <typename SyscallFn>
  static LIBC_NAMESPACE::ErrorOr<LIBC_NAMESPACE::FutexWaitOutcome> wait_outcome(
      LIBC_NAMESPACE::Futex &futex, LIBC_NAMESPACE::FutexWordType expected,
      LIBC_NAMESPACE::cpp::optional<LIBC_NAMESPACE::Futex::Timeout> timeout,
      bool is_shared, LIBC_NAMESPACE::FutexSigAction sig_action,
      SyscallFn &&do_syscall) {
    return futex.wait_outcome_with_syscall(expected, timeout, is_shared,
                                           sig_action, do_syscall);
  }

  template <typename YieldFn>
  static void yield_on_unexpected_error(int err, YieldFn &&do_yield) {
    LIBC_NAMESPACE::Futex::yield_on_unexpected_error_with_fn(err, do_yield);
  }

  template <typename SyscallFn, typename YieldFn>
  static void wait_best_effort(LIBC_NAMESPACE::Futex &futex,
                               LIBC_NAMESPACE::FutexWordType expected,
                               bool is_shared, SyscallFn &&do_syscall,
                               YieldFn &&do_yield) {
    futex.wait_best_effort_with_hooks(expected, is_shared, do_syscall,
                                      do_yield);
  }
};

// Share one syscall functor type across test cases so all injected tests
// exercise a single template instantiation of Futex's private wait helpers.
struct FakeFutexSyscall {
  using Fn = int (*)(void *ctx, long nr, void *addr, uint32_t op, uint32_t val,
                     const void *ts, void *addr2, uint32_t val3);
  Fn fn;
  void *ctx;

  int operator()(long nr, void *addr, uint32_t op, uint32_t val, const void *ts,
                 void *addr2, uint32_t val3) const {
    return fn(ctx, nr, addr, op, val, ts, addr2, val3);
  }
};

template <typename Lambda>
static FakeFutexSyscall make_fake_syscall(Lambda &lambda) {
  return FakeFutexSyscall{
      [](void *ctx, long nr, void *addr, uint32_t op, uint32_t val,
         const void *ts, void *addr2, uint32_t val3) -> int {
        return (*static_cast<Lambda *>(ctx))(nr, addr, op, val, ts, addr2,
                                             val3);
      },
      &lambda,
  };
}

TEST(LlvmLibcSupportThreadsFutexUtilsTest, BestEffortAndWaitHelpers) {
  LIBC_NAMESPACE::Futex word(1u);
  // Mismatched expected value returns immediately without blocking.
  word.wait_best_effort(0u);
  word.wake_one();
  word.wake_all();

  auto mismatch_wait = word.wait(0u);
  ASSERT_TRUE(mismatch_wait.has_value());
  EXPECT_EQ(mismatch_wait.value(), 0);

  auto expired = LIBC_NAMESPACE::internal::AbsTimeout::from_timespec(
      timespec{0, 0}, /*realtime=*/false);
  ASSERT_TRUE(expired.has_value());
  auto timed_wait = word.wait(1u, *expired);
  ASSERT_FALSE(timed_wait.has_value());
  EXPECT_EQ(timed_wait.error(), ETIMEDOUT);

  int yields = 0;
  auto count_yield = [&] { ++yields; };
  auto fn_ok = [](long, void *, uint32_t, uint32_t, const void *, void *,
                  uint32_t) -> int { return 0; };
  LIBC_NAMESPACE::FutexTestAccess::wait_best_effort(
      word, 1u, /*is_shared=*/false, make_fake_syscall(fn_ok), count_yield);
  EXPECT_EQ(yields, 0);

  auto fn_eperm = [](long, void *, uint32_t, uint32_t, const void *, void *,
                     uint32_t) -> int { return -EPERM; };
  LIBC_NAMESPACE::FutexTestAccess::wait_best_effort(
      word, 1u, /*is_shared=*/false, make_fake_syscall(fn_eperm), count_yield);
  EXPECT_EQ(yields, 1);
}

TEST(LlvmLibcSupportThreadsFutexUtilsTest, WaitUntimedOutcome) {
  // Value mismatch returns ValueChanged without invoking the syscall.
  LIBC_NAMESPACE::Futex f(2u);
  int calls = 0;
  auto count_ok = [&](long, void *, uint32_t, uint32_t, const void *, void *,
                      uint32_t) -> int {
    ++calls;
    return 0;
  };
  auto mismatch = LIBC_NAMESPACE::FutexTestAccess::wait_untimed_outcome(
      f, /*expected=*/1u, /*is_shared=*/false,
      LIBC_NAMESPACE::FutexSigAction::Restart, make_fake_syscall(count_ok));
  ASSERT_TRUE(mismatch.has_value());
  EXPECT_EQ(mismatch.value(), LIBC_NAMESPACE::FutexWaitOutcome::ValueChanged);
  EXPECT_EQ(calls, 0);

  // EINTR + Exit surfaces EINTR immediately after a single syscall.
  f.store(1u, LIBC_NAMESPACE::cpp::MemoryOrder::RELAXED);
  calls = 0;
  auto fn_eintr_exit = [&](long, void *, uint32_t op, uint32_t exp,
                           const void *to, void *, uint32_t val3) -> int {
    ++calls;
    if (op == FUTEX_WAIT_PRIVATE && exp == 1u && to == nullptr && val3 == 0u)
      return -EINTR;
    return -EINVAL;
  };
  auto eintr_exit = LIBC_NAMESPACE::FutexTestAccess::wait_untimed_outcome(
      f, /*expected=*/1u, /*is_shared=*/false,
      LIBC_NAMESPACE::FutexSigAction::Exit, make_fake_syscall(fn_eintr_exit));
  ASSERT_FALSE(eintr_exit.has_value());
  EXPECT_EQ(eintr_exit.error(), EINTR);
  EXPECT_EQ(calls, 1);

  // EINTR + Restart retries until woken by kernel (0 -> Woken).
  calls = 0;
  auto fn_eintr_restart = [&](long, void *, uint32_t op, uint32_t,
                              const void *to, void *, uint32_t) -> int {
    ++calls;
    if (op != FUTEX_WAIT || to != nullptr)
      return -EINVAL;
    return calls < 3 ? -EINTR : 0;
  };
  auto eintr_restart = LIBC_NAMESPACE::FutexTestAccess::wait_untimed_outcome(
      f, /*expected=*/1u, /*is_shared=*/true,
      LIBC_NAMESPACE::FutexSigAction::Restart,
      make_fake_syscall(fn_eintr_restart));
  ASSERT_TRUE(eintr_restart.has_value());
  EXPECT_EQ(eintr_restart.value(), LIBC_NAMESPACE::FutexWaitOutcome::Woken);
  EXPECT_EQ(calls, 3);

  // EAGAIN maps to ValueChanged.
  auto fn_eagain = [](long, void *, uint32_t, uint32_t, const void *, void *,
                      uint32_t) -> int { return -EAGAIN; };
  auto eagain = LIBC_NAMESPACE::FutexTestAccess::wait_untimed_outcome(
      f, /*expected=*/1u, /*is_shared=*/false,
      LIBC_NAMESPACE::FutexSigAction::Restart, make_fake_syscall(fn_eagain));
  ASSERT_TRUE(eagain.has_value());
  EXPECT_EQ(eagain.value(), LIBC_NAMESPACE::FutexWaitOutcome::ValueChanged);

  // Unexpected error propagates directly for caller-managed backoff.
  auto fn_eperm = [](long, void *, uint32_t, uint32_t, const void *, void *,
                     uint32_t) -> int { return -EPERM; };
  auto eperm = LIBC_NAMESPACE::FutexTestAccess::wait_untimed_outcome(
      f, /*expected=*/1u, /*is_shared=*/false,
      LIBC_NAMESPACE::FutexSigAction::Restart, make_fake_syscall(fn_eperm));
  ASSERT_FALSE(eperm.has_value());
  EXPECT_EQ(eperm.error(), EPERM);
}

TEST(LlvmLibcSupportThreadsFutexUtilsTest, WaitOutcomeDirectPaths) {
  LIBC_NAMESPACE::Futex f(1u);

  // Untimed wait_outcome delegates to plain FUTEX_WAIT[_PRIVATE].
  uint32_t seen_op = 0;
  auto fn_untimed = [&](long, void *, uint32_t op, uint32_t, const void *to,
                        void *, uint32_t val3) -> int {
    seen_op = op;
    return (to == nullptr && val3 == 0u) ? 0 : -EINVAL;
  };
  auto untimed = LIBC_NAMESPACE::FutexTestAccess::wait_outcome(
      f, 1u, LIBC_NAMESPACE::cpp::nullopt, /*is_shared=*/false,
      LIBC_NAMESPACE::FutexSigAction::Restart, make_fake_syscall(fn_untimed));
  ASSERT_TRUE(untimed.has_value());
  EXPECT_EQ(untimed.value(), LIBC_NAMESPACE::FutexWaitOutcome::Woken);
  EXPECT_EQ(seen_op, static_cast<uint32_t>(FUTEX_WAIT_PRIVATE));

  auto mono_dl = LIBC_NAMESPACE::internal::AbsTimeout::from_timespec(
      timespec{100, 0}, /*realtime=*/false);
  ASSERT_TRUE(mono_dl.has_value());

  // Value mismatch before syscall returns ValueChanged without syscall.
  int calls = 0;
  auto fn_count_ok = [&](long, void *, uint32_t, uint32_t, const void *, void *,
                         uint32_t) -> int {
    ++calls;
    return 0;
  };
  auto mismatch = LIBC_NAMESPACE::FutexTestAccess::wait_outcome(
      f, 2u, *mono_dl, /*is_shared=*/false,
      LIBC_NAMESPACE::FutexSigAction::Restart, make_fake_syscall(fn_count_ok));
  ASSERT_TRUE(mismatch.has_value());
  EXPECT_EQ(mismatch.value(), LIBC_NAMESPACE::FutexWaitOutcome::ValueChanged);
  EXPECT_EQ(calls, 0);

  // Timed EINTR Restart -> Woken on shared realtime deadline.
  auto rt_dl = LIBC_NAMESPACE::internal::AbsTimeout::from_timespec(
      timespec{100, 0}, /*realtime=*/true);
  ASSERT_TRUE(rt_dl.has_value());
  calls = 0;
  auto fn_rt = [&](long, void *, uint32_t op, uint32_t, const void *to, void *,
                   uint32_t val3) -> int {
    ++calls;
    if (op != (FUTEX_WAIT_BITSET | FUTEX_CLOCK_REALTIME) || to == nullptr ||
        val3 != FUTEX_BITSET_MATCH_ANY)
      return -EINVAL;
    return calls == 1 ? -EINTR : 0;
  };
  auto rt_woken = LIBC_NAMESPACE::FutexTestAccess::wait_outcome(
      f, 1u, *rt_dl, /*is_shared=*/true,
      LIBC_NAMESPACE::FutexSigAction::Restart, make_fake_syscall(fn_rt));
  ASSERT_TRUE(rt_woken.has_value());
  EXPECT_EQ(rt_woken.value(), LIBC_NAMESPACE::FutexWaitOutcome::Woken);
  EXPECT_EQ(calls, 2);

  // Timed EINTR Exit surfaces EINTR immediately.
  auto fn_eintr = [](long, void *, uint32_t, uint32_t, const void *, void *,
                     uint32_t) -> int { return -EINTR; };
  auto timed_eintr = LIBC_NAMESPACE::FutexTestAccess::wait_outcome(
      f, 1u, *mono_dl, /*is_shared=*/false,
      LIBC_NAMESPACE::FutexSigAction::Exit, make_fake_syscall(fn_eintr));
  ASSERT_FALSE(timed_eintr.has_value());
  EXPECT_EQ(timed_eintr.error(), EINTR);

  // Timed EAGAIN maps to ValueChanged.
  auto fn_eagain = [](long, void *, uint32_t, uint32_t, const void *, void *,
                      uint32_t) -> int { return -EAGAIN; };
  auto timed_eagain = LIBC_NAMESPACE::FutexTestAccess::wait_outcome(
      f, 1u, *mono_dl, /*is_shared=*/false,
      LIBC_NAMESPACE::FutexSigAction::Restart, make_fake_syscall(fn_eagain));
  ASSERT_TRUE(timed_eagain.has_value());
  EXPECT_EQ(timed_eagain.value(),
            LIBC_NAMESPACE::FutexWaitOutcome::ValueChanged);

  // Timed ETIMEDOUT and EINVAL propagate directly.
  auto fn_etimedout = [](long, void *, uint32_t, uint32_t, const void *, void *,
                         uint32_t) -> int { return -ETIMEDOUT; };
  auto timed_out = LIBC_NAMESPACE::FutexTestAccess::wait_outcome(
      f, 1u, *mono_dl, /*is_shared=*/false,
      LIBC_NAMESPACE::FutexSigAction::Restart, make_fake_syscall(fn_etimedout));
  ASSERT_FALSE(timed_out.has_value());
  EXPECT_EQ(timed_out.error(), ETIMEDOUT);

  auto fn_einval = [](long, void *, uint32_t, uint32_t, const void *, void *,
                      uint32_t) -> int { return -EINVAL; };
  auto timed_einval = LIBC_NAMESPACE::FutexTestAccess::wait_outcome(
      f, 1u, *mono_dl, /*is_shared=*/false,
      LIBC_NAMESPACE::FutexSigAction::Restart, make_fake_syscall(fn_einval));
  ASSERT_FALSE(timed_einval.has_value());
  EXPECT_EQ(timed_einval.error(), EINVAL);
}

TEST(LlvmLibcSupportThreadsFutexUtilsTest, YieldOnUnexpectedError) {
  int yields = 0;
  auto count_yield = [&] { ++yields; };

  LIBC_NAMESPACE::FutexTestAccess::yield_on_unexpected_error(ETIMEDOUT,
                                                             count_yield);
  EXPECT_EQ(yields, 0);

  LIBC_NAMESPACE::FutexTestAccess::yield_on_unexpected_error(EINTR,
                                                             count_yield);
  EXPECT_EQ(yields, 0);

  LIBC_NAMESPACE::FutexTestAccess::yield_on_unexpected_error(EPERM,
                                                             count_yield);
  EXPECT_EQ(yields, 1);

  LIBC_NAMESPACE::FutexTestAccess::yield_on_unexpected_error(EINVAL,
                                                             count_yield);
  EXPECT_EQ(yields, 2);

  // Also exercise the real yield_thread() wrapper.
  LIBC_NAMESPACE::Futex::yield_on_unexpected_error(EPERM);
}
#endif
