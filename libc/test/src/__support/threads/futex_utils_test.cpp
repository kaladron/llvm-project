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
#include "hdr/signal_macros.h"
#include "hdr/stdint_proxy.h"
#include "hdr/sys_wait_macros.h"
#include "hdr/time_macros.h"
#include "hdr/types/clockid_t.h"
#include "hdr/types/pid_t.h"
#include "hdr/types/struct_timespec.h"
#include "hdr/types/time_t.h"
#include "src/__support/CPP/atomic.h"
#include "src/__support/CPP/limits.h"
#include "src/__support/CPP/scope.h"
#include "src/__support/OSUtil/linux/syscall_wrappers/clock_gettime.h"
#include "src/__support/OSUtil/linux/syscall_wrappers/wait4.h"
#include "src/__support/OSUtil/syscall.h"
#include "src/__support/error_or.h"
#include "src/__support/threads/futex_wait_outcome.h"
#include "src/__support/time/abs_timeout.h"
#include <linux/filter.h>
#include <linux/futex.h>
#include <linux/prctl.h>
#include <linux/seccomp.h>
#if defined(SYS_futex_time64) || defined(SYS_clock_gettime64)
#include <linux/time_types.h>
#endif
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
  static bool is_bitset_rejected() {
    return LIBC_NAMESPACE::internal::futex_wait_bitset_rejected.load(
        LIBC_NAMESPACE::cpp::MemoryOrder::RELAXED);
  }

  static void set_bitset_rejected(bool rejected) {
    LIBC_NAMESPACE::internal::futex_wait_bitset_rejected.store(
        rejected, LIBC_NAMESPACE::cpp::MemoryOrder::RELAXED);
  }

  static constexpr LIBC_NAMESPACE::cpp::optional<timespec>
  remaining_since(timespec deadline, timespec now) {
    return LIBC_NAMESPACE::Futex::FutexDeadline{deadline}.remaining_since(now);
  }

  static LIBC_NAMESPACE::ErrorOr<timespec> read_futex_clock(clockid_t clk) {
    return LIBC_NAMESPACE::Futex::read_futex_clock(clk);
  }

  template <typename SyscallFn>
  static LIBC_NAMESPACE::ErrorOr<LIBC_NAMESPACE::FutexWaitOutcome>
  wait_untimed_outcome(LIBC_NAMESPACE::Futex &futex,
                       LIBC_NAMESPACE::FutexWordType expected, bool is_shared,
                       LIBC_NAMESPACE::FutexSigAction sig_action,
                       SyscallFn &&do_syscall) {
    return futex.wait_untimed_outcome_with_syscall(expected, is_shared,
                                                   sig_action, do_syscall);
  }

  template <typename SyscallFn, typename ClockFn>
  static LIBC_NAMESPACE::ErrorOr<LIBC_NAMESPACE::FutexWaitOutcome> wait_outcome(
      LIBC_NAMESPACE::Futex &futex, LIBC_NAMESPACE::FutexWordType expected,
      LIBC_NAMESPACE::cpp::optional<LIBC_NAMESPACE::Futex::Timeout> timeout,
      bool is_shared, LIBC_NAMESPACE::FutexSigAction sig_action,
      SyscallFn &&do_syscall, ClockFn &&read_clock) {
    return futex.wait_outcome_with_hooks(expected, timeout, is_shared,
                                         sig_action, do_syscall, read_clock);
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

// Share one syscall functor type and one clock functor type across test cases
// so all injected tests exercise a single template instantiation of Futex's
// private wait helpers.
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

struct FakeFutexClock {
  using Fn = LIBC_NAMESPACE::ErrorOr<timespec> (*)(void *ctx, clockid_t clk);
  Fn fn;
  void *ctx;

  LIBC_NAMESPACE::ErrorOr<timespec> operator()(clockid_t clk) const {
    return fn(ctx, clk);
  }
};

template <typename Lambda>
static FakeFutexClock make_fake_clock(Lambda &lambda) {
  return FakeFutexClock{
      [](void *ctx, clockid_t clk) -> LIBC_NAMESPACE::ErrorOr<timespec> {
        return (*static_cast<Lambda *>(ctx))(clk);
      },
      &lambda,
  };
}

static timespec read_futex_timespec(const void *ts) {
#if defined(SYS_futex_time64)
  if constexpr (!(sizeof(timespec) == sizeof(__kernel_timespec) &&
                  sizeof(timespec::tv_sec) ==
                      sizeof(__kernel_timespec::tv_sec) &&
                  sizeof(timespec::tv_nsec) ==
                      sizeof(__kernel_timespec::tv_nsec))) {
    const auto *kts = static_cast<const __kernel_timespec *>(ts);
    return timespec{static_cast<time_t>(kts->tv_sec),
                    static_cast<decltype(timespec::tv_nsec)>(kts->tv_nsec)};
  }
#endif
  return *static_cast<const timespec *>(ts);
}

TEST(LlvmLibcSupportThreadsFutexUtilsTest, BestEffortAndWaitHelpers) {
  const bool saved_latch =
      LIBC_NAMESPACE::FutexTestAccess::is_bitset_rejected();
  LIBC_NAMESPACE::cpp::scope_exit restore_latch([saved_latch]() {
    LIBC_NAMESPACE::FutexTestAccess::set_bitset_rejected(saved_latch);
  });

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
  const bool saved_latch =
      LIBC_NAMESPACE::FutexTestAccess::is_bitset_rejected();
  LIBC_NAMESPACE::cpp::scope_exit restore_latch([saved_latch]() {
    LIBC_NAMESPACE::FutexTestAccess::set_bitset_rejected(saved_latch);
  });
  LIBC_NAMESPACE::FutexTestAccess::set_bitset_rejected(false);

  LIBC_NAMESPACE::Futex f(1u);
  auto unused_clock = [](clockid_t) -> LIBC_NAMESPACE::ErrorOr<timespec> {
    return LIBC_NAMESPACE::cpp::unexpected(EINVAL);
  };

  // Untimed wait_outcome delegates to plain FUTEX_WAIT[_PRIVATE].
  uint32_t seen_op = 0;
  auto fn_untimed = [&](long, void *, uint32_t op, uint32_t, const void *to,
                        void *, uint32_t val3) -> int {
    seen_op = op;
    return (to == nullptr && val3 == 0u) ? 0 : -EINVAL;
  };
  auto untimed = LIBC_NAMESPACE::FutexTestAccess::wait_outcome(
      f, 1u, LIBC_NAMESPACE::cpp::nullopt, /*is_shared=*/false,
      LIBC_NAMESPACE::FutexSigAction::Restart, make_fake_syscall(fn_untimed),
      make_fake_clock(unused_clock));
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
      LIBC_NAMESPACE::FutexSigAction::Restart, make_fake_syscall(fn_count_ok),
      make_fake_clock(unused_clock));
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
      LIBC_NAMESPACE::FutexSigAction::Restart, make_fake_syscall(fn_rt),
      make_fake_clock(unused_clock));
  ASSERT_TRUE(rt_woken.has_value());
  EXPECT_EQ(rt_woken.value(), LIBC_NAMESPACE::FutexWaitOutcome::Woken);
  EXPECT_EQ(calls, 2);

  // Timed EINTR Exit surfaces EINTR immediately.
  auto fn_eintr = [](long, void *, uint32_t, uint32_t, const void *, void *,
                     uint32_t) -> int { return -EINTR; };
  auto timed_eintr = LIBC_NAMESPACE::FutexTestAccess::wait_outcome(
      f, 1u, *mono_dl, /*is_shared=*/false,
      LIBC_NAMESPACE::FutexSigAction::Exit, make_fake_syscall(fn_eintr),
      make_fake_clock(unused_clock));
  ASSERT_FALSE(timed_eintr.has_value());
  EXPECT_EQ(timed_eintr.error(), EINTR);

  // Timed EAGAIN maps to ValueChanged.
  auto fn_eagain = [](long, void *, uint32_t, uint32_t, const void *, void *,
                      uint32_t) -> int { return -EAGAIN; };
  auto timed_eagain = LIBC_NAMESPACE::FutexTestAccess::wait_outcome(
      f, 1u, *mono_dl, /*is_shared=*/false,
      LIBC_NAMESPACE::FutexSigAction::Restart, make_fake_syscall(fn_eagain),
      make_fake_clock(unused_clock));
  ASSERT_TRUE(timed_eagain.has_value());
  EXPECT_EQ(timed_eagain.value(),
            LIBC_NAMESPACE::FutexWaitOutcome::ValueChanged);

  // Timed ETIMEDOUT and EINVAL propagate directly without latching fallback.
  auto fn_etimedout = [](long, void *, uint32_t, uint32_t, const void *, void *,
                         uint32_t) -> int { return -ETIMEDOUT; };
  auto timed_out = LIBC_NAMESPACE::FutexTestAccess::wait_outcome(
      f, 1u, *mono_dl, /*is_shared=*/false,
      LIBC_NAMESPACE::FutexSigAction::Restart, make_fake_syscall(fn_etimedout),
      make_fake_clock(unused_clock));
  ASSERT_FALSE(timed_out.has_value());
  EXPECT_EQ(timed_out.error(), ETIMEDOUT);
  EXPECT_FALSE(LIBC_NAMESPACE::FutexTestAccess::is_bitset_rejected());

  auto fn_einval = [](long, void *, uint32_t, uint32_t, const void *, void *,
                      uint32_t) -> int { return -EINVAL; };
  auto timed_einval = LIBC_NAMESPACE::FutexTestAccess::wait_outcome(
      f, 1u, *mono_dl, /*is_shared=*/false,
      LIBC_NAMESPACE::FutexSigAction::Restart, make_fake_syscall(fn_einval),
      make_fake_clock(unused_clock));
  ASSERT_FALSE(timed_einval.has_value());
  EXPECT_EQ(timed_einval.error(), EINVAL);
  EXPECT_FALSE(LIBC_NAMESPACE::FutexTestAccess::is_bitset_rejected());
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

TEST(LlvmLibcSupportThreadsFutexUtilsTest, FutexDeadlineRemainingSince) {
  using SecT = decltype(timespec::tv_sec);
  using NsecT = decltype(timespec::tv_nsec);
  constexpr SecT MAX_SEC = LIBC_NAMESPACE::cpp::numeric_limits<SecT>::max();
  constexpr SecT MIN_SEC = LIBC_NAMESPACE::cpp::numeric_limits<SecT>::min();
  constexpr NsecT NS_PER_SEC = 1'000'000'000L;

  // Expired deadlines return nullopt.
  EXPECT_FALSE(LIBC_NAMESPACE::FutexTestAccess::remaining_since(
                   timespec{10, 500}, timespec{10, 500})
                   .has_value());
  EXPECT_FALSE(LIBC_NAMESPACE::FutexTestAccess::remaining_since(
                   timespec{10, 500}, timespec{10, 501})
                   .has_value());
  EXPECT_FALSE(LIBC_NAMESPACE::FutexTestAccess::remaining_since(
                   timespec{10, 500}, timespec{11, 0})
                   .has_value());

  // Sub-second remainder without borrow.
  auto subsec = LIBC_NAMESPACE::FutexTestAccess::remaining_since(
      timespec{10, 500'000'000L}, timespec{10, 100'000'000L});
  ASSERT_TRUE(subsec.has_value());
  EXPECT_EQ(subsec->tv_sec, static_cast<SecT>(0));
  EXPECT_EQ(subsec->tv_nsec, static_cast<NsecT>(400'000'000L));

  // Remainder requiring nanosecond borrow across a second boundary.
  auto borrow = LIBC_NAMESPACE::FutexTestAccess::remaining_since(
      timespec{11, 200'000'000L}, timespec{10, 700'000'000L});
  ASSERT_TRUE(borrow.has_value());
  EXPECT_EQ(borrow->tv_sec, static_cast<SecT>(0));
  EXPECT_EQ(borrow->tv_nsec, static_cast<NsecT>(500'000'000L));

  // Multi-second remainder.
  auto multi = LIBC_NAMESPACE::FutexTestAccess::remaining_since(
      timespec{15, 250'000'000L}, timespec{10, 0});
  ASSERT_TRUE(multi.has_value());
  EXPECT_EQ(multi->tv_sec, static_cast<SecT>(5));
  EXPECT_EQ(multi->tv_nsec, static_cast<NsecT>(250'000'000L));

  // Negative CLOCK_REALTIME without overflow.
  auto neg_ok = LIBC_NAMESPACE::FutexTestAccess::remaining_since(
      timespec{5, 0}, timespec{-3, 0});
  ASSERT_TRUE(neg_ok.has_value());
  EXPECT_EQ(neg_ok->tv_sec, static_cast<SecT>(8));
  EXPECT_EQ(neg_ok->tv_nsec, static_cast<NsecT>(0));

  // Negative CLOCK_REALTIME with a saturated future deadline clamps without UB.
  auto neg_sat = LIBC_NAMESPACE::FutexTestAccess::remaining_since(
      timespec{MAX_SEC, 0}, timespec{-10, 0});
  ASSERT_TRUE(neg_sat.has_value());
  EXPECT_EQ(neg_sat->tv_sec, MAX_SEC);
  EXPECT_EQ(neg_sat->tv_nsec, NS_PER_SEC - 1);

  auto min_sat = LIBC_NAMESPACE::FutexTestAccess::remaining_since(
      timespec{0, 0}, timespec{MIN_SEC, 0});
  ASSERT_TRUE(min_sat.has_value());
  EXPECT_EQ(min_sat->tv_sec, MAX_SEC);
  EXPECT_EQ(min_sat->tv_nsec, NS_PER_SEC - 1);

  // Exercise read_futex_clock on both a valid and an invalid clock ID.
  auto mono_now =
      LIBC_NAMESPACE::FutexTestAccess::read_futex_clock(CLOCK_MONOTONIC);
  ASSERT_TRUE(mono_now.has_value());
  auto invalid_now = LIBC_NAMESPACE::FutexTestAccess::read_futex_clock(
      static_cast<clockid_t>(-1));
  ASSERT_FALSE(invalid_now.has_value());
  EXPECT_EQ(invalid_now.error(), EINVAL);
}

TEST(LlvmLibcSupportThreadsFutexUtilsTest, WaitTimedSeccompRelativeFallback) {
  const bool saved_latch =
      LIBC_NAMESPACE::FutexTestAccess::is_bitset_rejected();
  LIBC_NAMESPACE::cpp::scope_exit restore_latch([saved_latch]() {
    LIBC_NAMESPACE::FutexTestAccess::set_bitset_rejected(saved_latch);
  });

  // Verify both -EPERM and -ENOSYS latch fallback after a single probe, slice
  // multi-second waits into 1 s relative FUTEX_WAIT chunks followed by the
  // sub-second remainder, and skip FUTEX_WAIT_BITSET on subsequent calls.
  const int errs[2] = {-EPERM, -ENOSYS};
  for (int err : errs) {
    LIBC_NAMESPACE::FutexTestAccess::set_bitset_rejected(false);
    LIBC_NAMESPACE::Futex f(1u);
    auto dl = LIBC_NAMESPACE::internal::AbsTimeout::from_timespec(
        timespec{12, 500'000'000L}, /*realtime=*/false);
    ASSERT_TRUE(dl.has_value());

    const timespec mono_steps[4] = {
        {10, 0},
        {11, 0},
        {12, 0},
        {12, 500'000'000L},
    };
    int clock_idx = 0;
    clockid_t last_clk = -1;
    auto fake_mono_clk =
        [&](clockid_t clk) -> LIBC_NAMESPACE::ErrorOr<timespec> {
      last_clk = clk;
      return mono_steps[clock_idx < 4 ? clock_idx++ : 3];
    };

    int bitset_calls = 0;
    int plain_calls = 0;
    timespec seen_slices[3]{};
    auto fake_sys = [&](long, void *, uint32_t op, uint32_t, const void *ts,
                        void *, uint32_t) -> int {
      if ((op & ~static_cast<uint32_t>(FUTEX_CLOCK_REALTIME)) ==
          FUTEX_WAIT_BITSET_PRIVATE) {
        ++bitset_calls;
        return err;
      }
      EXPECT_EQ(op, static_cast<uint32_t>(FUTEX_WAIT_PRIVATE));
      if (ts != nullptr && plain_calls < 3)
        seen_slices[plain_calls] = read_futex_timespec(ts);
      ++plain_calls;
      return -ETIMEDOUT;
    };

    auto res = LIBC_NAMESPACE::FutexTestAccess::wait_outcome(
        f, 1u, *dl, /*is_shared=*/false,
        LIBC_NAMESPACE::FutexSigAction::Restart, make_fake_syscall(fake_sys),
        make_fake_clock(fake_mono_clk));
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(res.error(), ETIMEDOUT);
    EXPECT_TRUE(LIBC_NAMESPACE::FutexTestAccess::is_bitset_rejected());
    EXPECT_EQ(bitset_calls, 1);
    EXPECT_EQ(plain_calls, 3);
    EXPECT_EQ(last_clk, static_cast<clockid_t>(CLOCK_MONOTONIC));
    EXPECT_EQ(seen_slices[0].tv_sec, static_cast<time_t>(1));
    EXPECT_EQ(seen_slices[0].tv_nsec, 0L);
    EXPECT_EQ(seen_slices[1].tv_sec, static_cast<time_t>(1));
    EXPECT_EQ(seen_slices[1].tv_nsec, 0L);
    EXPECT_EQ(seen_slices[2].tv_sec, static_cast<time_t>(0));
    EXPECT_EQ(seen_slices[2].tv_nsec, 500'000'000L);

    // Subsequent CLOCK_REALTIME call must skip FUTEX_WAIT_BITSET and wake
    // cleanly when relative FUTEX_WAIT returns 0.
    auto rt_dl = LIBC_NAMESPACE::internal::AbsTimeout::from_timespec(
        timespec{20, 250'000'000L}, /*realtime=*/true);
    ASSERT_TRUE(rt_dl.has_value());
    clockid_t rt_clk = -1;
    auto fake_rt_clk = [&](clockid_t clk) -> LIBC_NAMESPACE::ErrorOr<timespec> {
      rt_clk = clk;
      return timespec{20, 0};
    };
    int rt_plain_calls = 0;
    timespec rt_slice{};
    auto fake_rt_sys = [&](long, void *, uint32_t op, uint32_t, const void *ts,
                           void *, uint32_t) -> int {
      if ((op & ~static_cast<uint32_t>(FUTEX_CLOCK_REALTIME)) ==
          FUTEX_WAIT_BITSET_PRIVATE) {
        ++bitset_calls;
        return -EINVAL;
      }
      ++rt_plain_calls;
      if (ts != nullptr)
        rt_slice = read_futex_timespec(ts);
      return 0;
    };
    auto rt_res = LIBC_NAMESPACE::FutexTestAccess::wait_outcome(
        f, 1u, *rt_dl, /*is_shared=*/false,
        LIBC_NAMESPACE::FutexSigAction::Restart, make_fake_syscall(fake_rt_sys),
        make_fake_clock(fake_rt_clk));
    ASSERT_TRUE(rt_res.has_value());
    EXPECT_EQ(rt_res.value(), LIBC_NAMESPACE::FutexWaitOutcome::Woken);
    EXPECT_EQ(bitset_calls, 1);
    EXPECT_EQ(rt_plain_calls, 1);
    EXPECT_EQ(rt_clk, static_cast<clockid_t>(CLOCK_REALTIME));
    EXPECT_EQ(rt_slice.tv_sec, static_cast<time_t>(0));
    EXPECT_EQ(rt_slice.tv_nsec, 250'000'000L);
  }

  // Remaining fallback branches with latch active.
  LIBC_NAMESPACE::FutexTestAccess::set_bitset_rejected(true);
  LIBC_NAMESPACE::Futex f(1u);
  auto dl = LIBC_NAMESPACE::internal::AbsTimeout::from_timespec(
      timespec{50, 0}, /*realtime=*/false);
  ASSERT_TRUE(dl.has_value());

  auto clk_before = [](clockid_t) -> LIBC_NAMESPACE::ErrorOr<timespec> {
    return timespec{49, 500'000'000L};
  };
  auto clk_after = [](clockid_t) -> LIBC_NAMESPACE::ErrorOr<timespec> {
    return timespec{50, 0};
  };
  auto clk_fail = [](clockid_t) -> LIBC_NAMESPACE::ErrorOr<timespec> {
    return LIBC_NAMESPACE::cpp::unexpected(EPERM);
  };

  // Clock read error returns cpp::unexpected(err) directly without syscall.
  int unexpected_calls = 0;
  auto fn_unexpected = [&](long, void *, uint32_t, uint32_t, const void *,
                           void *, uint32_t) -> int {
    ++unexpected_calls;
    return 0;
  };
  auto clk_err_res = LIBC_NAMESPACE::FutexTestAccess::wait_outcome(
      f, 1u, *dl, /*is_shared=*/false, LIBC_NAMESPACE::FutexSigAction::Restart,
      make_fake_syscall(fn_unexpected), make_fake_clock(clk_fail));
  ASSERT_FALSE(clk_err_res.has_value());
  EXPECT_EQ(clk_err_res.error(), EPERM);
  EXPECT_EQ(unexpected_calls, 0);

  // Already-expired deadline returns ETIMEDOUT without syscall.
  auto exp_res = LIBC_NAMESPACE::FutexTestAccess::wait_outcome(
      f, 1u, *dl, /*is_shared=*/false, LIBC_NAMESPACE::FutexSigAction::Restart,
      make_fake_syscall(fn_unexpected), make_fake_clock(clk_after));
  ASSERT_FALSE(exp_res.has_value());
  EXPECT_EQ(exp_res.error(), ETIMEDOUT);
  EXPECT_EQ(unexpected_calls, 0);

  // Pre-loop value mismatch returns ValueChanged without syscall.
  auto pre_changed = LIBC_NAMESPACE::FutexTestAccess::wait_outcome(
      f, 2u, *dl, /*is_shared=*/false, LIBC_NAMESPACE::FutexSigAction::Restart,
      make_fake_syscall(fn_unexpected), make_fake_clock(clk_before));
  ASSERT_TRUE(pre_changed.has_value());
  EXPECT_EQ(pre_changed.value(),
            LIBC_NAMESPACE::FutexWaitOutcome::ValueChanged);
  EXPECT_EQ(unexpected_calls, 0);

  // Shared relative FUTEX_WAIT returning -EAGAIN maps to ValueChanged.
  uint32_t shared_op = 0;
  auto fn_eagain = [&](long, void *, uint32_t op, uint32_t, const void *,
                       void *, uint32_t) -> int {
    shared_op = op;
    return -EAGAIN;
  };
  auto eagain_res = LIBC_NAMESPACE::FutexTestAccess::wait_outcome(
      f, 1u, *dl, /*is_shared=*/true, LIBC_NAMESPACE::FutexSigAction::Restart,
      make_fake_syscall(fn_eagain), make_fake_clock(clk_before));
  ASSERT_TRUE(eagain_res.has_value());
  EXPECT_EQ(eagain_res.value(), LIBC_NAMESPACE::FutexWaitOutcome::ValueChanged);
  EXPECT_EQ(shared_op, static_cast<uint32_t>(FUTEX_WAIT));

  // -EINTR with Exit returns EINTR immediately; with Restart retries.
  int eintr_calls = 0;
  auto fn_eintr_exit = [&](long, void *, uint32_t, uint32_t, const void *,
                           void *, uint32_t) -> int {
    ++eintr_calls;
    return -EINTR;
  };
  auto eintr_exit = LIBC_NAMESPACE::FutexTestAccess::wait_outcome(
      f, 1u, *dl, /*is_shared=*/false, LIBC_NAMESPACE::FutexSigAction::Exit,
      make_fake_syscall(fn_eintr_exit), make_fake_clock(clk_before));
  ASSERT_FALSE(eintr_exit.has_value());
  EXPECT_EQ(eintr_exit.error(), EINTR);
  EXPECT_EQ(eintr_calls, 1);

  int restart_calls = 0;
  auto fn_eintr_restart = [&](long, void *, uint32_t, uint32_t, const void *,
                              void *, uint32_t) -> int {
    ++restart_calls;
    return restart_calls == 1 ? -EINTR : 0;
  };
  auto eintr_restart = LIBC_NAMESPACE::FutexTestAccess::wait_outcome(
      f, 1u, *dl, /*is_shared=*/false, LIBC_NAMESPACE::FutexSigAction::Restart,
      make_fake_syscall(fn_eintr_restart), make_fake_clock(clk_before));
  ASSERT_TRUE(eintr_restart.has_value());
  EXPECT_EQ(eintr_restart.value(), LIBC_NAMESPACE::FutexWaitOutcome::Woken);
  EXPECT_EQ(restart_calls, 2);

  // Unexpected error from relative FUTEX_WAIT propagates directly.
  auto fn_einval = [](long, void *, uint32_t, uint32_t, const void *, void *,
                      uint32_t) -> int { return -EINVAL; };
  auto einval_res = LIBC_NAMESPACE::FutexTestAccess::wait_outcome(
      f, 1u, *dl, /*is_shared=*/false, LIBC_NAMESPACE::FutexSigAction::Restart,
      make_fake_syscall(fn_einval), make_fake_clock(clk_before));
  ASSERT_FALSE(einval_res.has_value());
  EXPECT_EQ(einval_res.error(), EINVAL);
}

#if defined(__x86_64__) || defined(__aarch64__) ||                             \
    (defined(__riscv) && __riscv_xlen == 64)
static constexpr sock_filter make_bpf_stmt(uint16_t code, uint32_t k) {
  return sock_filter{code, 0, 0, k};
}

static constexpr sock_filter make_bpf_jump(uint16_t code, uint32_t k,
                                           uint8_t jt, uint8_t jf) {
  return sock_filter{code, jt, jf, k};
}

static LIBC_NAMESPACE::ErrorOr<LIBC_NAMESPACE::internal::AbsTimeout>
make_future_deadline(clockid_t clk, int64_t delta_ns, bool realtime) {
  timespec now{};
  auto clk_res = LIBC_NAMESPACE::linux_syscalls::clock_gettime(clk, &now);
  if (!clk_res.has_value())
    return LIBC_NAMESPACE::cpp::unexpected(clk_res.error());
  int64_t total_ns = static_cast<int64_t>(now.tv_nsec) + delta_ns;
  now.tv_sec += static_cast<time_t>(total_ns / 1'000'000'000LL);
  now.tv_nsec = static_cast<decltype(now.tv_nsec)>(total_ns % 1'000'000'000LL);
  auto dl = LIBC_NAMESPACE::internal::AbsTimeout::from_timespec(now, realtime);
  if (!dl.has_value())
    return LIBC_NAMESPACE::cpp::unexpected(EINVAL);
  return *dl;
}

// Verify that when a real seccomp-BPF filter rejects FUTEX_WAIT_BITSET with
// EPERM, timed Futex::wait_outcome falls back to sliced relative FUTEX_WAIT
// and returns ETIMEDOUT for both CLOCK_MONOTONIC and CLOCK_REALTIME deadlines.
TEST(LlvmLibcSupportThreadsFutexUtilsTest,
     WaitTimedSeccompBpfFilterBlocksBitset) {
  constexpr int SECCOMP_UNAVAILABLE_EXIT = 77;
#ifdef SYS_fork
  long pid = LIBC_NAMESPACE::syscall_impl<long>(SYS_fork);
#elif defined(SYS_clone)
  long pid = LIBC_NAMESPACE::syscall_impl<long>(SYS_clone, SIGCHLD, 0);
#endif
  ASSERT_GE(pid, 0L);
  if (pid == 0) {
    if (LIBC_NAMESPACE::syscall_impl<long>(SYS_prctl, PR_SET_NO_NEW_PRIVS, 1L,
                                           0L, 0L, 0L) != 0) {
      LIBC_NAMESPACE::syscall_impl<long>(
          SYS_exit_group, static_cast<long>(SECCOMP_UNAVAILABLE_EXIT));
    }
    constexpr uint32_t NR_OFF =
        static_cast<uint32_t>(__builtin_offsetof(seccomp_data, nr));
#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
    constexpr uint32_t OP_OFF =
        static_cast<uint32_t>(__builtin_offsetof(seccomp_data, args) +
                              sizeof(uint64_t) + sizeof(uint32_t));
#else
    constexpr uint32_t OP_OFF = static_cast<uint32_t>(
        __builtin_offsetof(seccomp_data, args) + sizeof(uint64_t));
#endif
    // Native-only test child, so matching seccomp_data.arch is unnecessary.
    sock_filter filter[] = {
        make_bpf_stmt(BPF_LD | BPF_W | BPF_ABS, NR_OFF),
        make_bpf_jump(BPF_JMP | BPF_JEQ | BPF_K,
                      static_cast<uint32_t>(SYS_futex), 0, 4),
        make_bpf_stmt(BPF_LD | BPF_W | BPF_ABS, OP_OFF),
        make_bpf_stmt(BPF_ALU | BPF_AND | BPF_K,
                      static_cast<uint32_t>(FUTEX_CMD_MASK)),
        make_bpf_jump(BPF_JMP | BPF_JEQ | BPF_K,
                      static_cast<uint32_t>(FUTEX_WAIT_BITSET), 0, 1),
        make_bpf_stmt(BPF_RET | BPF_K,
                      SECCOMP_RET_ERRNO |
                          (static_cast<uint32_t>(EPERM) & SECCOMP_RET_DATA)),
        make_bpf_stmt(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    sock_fprog prog{};
    prog.len = static_cast<unsigned short>(sizeof(filter) / sizeof(filter[0]));
    prog.filter = filter;
    if (LIBC_NAMESPACE::syscall_impl<long>(SYS_prctl, PR_SET_SECCOMP,
                                           SECCOMP_MODE_FILTER, &prog, 0L,
                                           0L) != 0) {
      LIBC_NAMESPACE::syscall_impl<long>(
          SYS_exit_group, static_cast<long>(SECCOMP_UNAVAILABLE_EXIT));
    }

    LIBC_NAMESPACE::Futex f(1u);
    auto mono_dl = make_future_deadline(CLOCK_MONOTONIC, 30'000'000LL,
                                        /*realtime=*/false);
    if (!mono_dl.has_value())
      LIBC_NAMESPACE::syscall_impl<long>(SYS_exit_group, 10L);
    auto mono_res = f.wait_outcome(1u, *mono_dl);
    if (mono_res.has_value() || mono_res.error() != ETIMEDOUT)
      LIBC_NAMESPACE::syscall_impl<long>(SYS_exit_group, 11L);
    if (!LIBC_NAMESPACE::FutexTestAccess::is_bitset_rejected())
      LIBC_NAMESPACE::syscall_impl<long>(SYS_exit_group, 14L);

    auto rt_dl = make_future_deadline(CLOCK_REALTIME, 30'000'000LL,
                                      /*realtime=*/true);
    if (!rt_dl.has_value())
      LIBC_NAMESPACE::syscall_impl<long>(SYS_exit_group, 12L);
    auto rt_res = f.wait_outcome(1u, *rt_dl);
    if (rt_res.has_value() || rt_res.error() != ETIMEDOUT)
      LIBC_NAMESPACE::syscall_impl<long>(SYS_exit_group, 13L);

    LIBC_NAMESPACE::syscall_impl<long>(SYS_exit_group, 0L);
  }

  int status = -1;
  auto waited = LIBC_NAMESPACE::linux_syscalls::wait4(static_cast<pid_t>(pid),
                                                      &status, 0, nullptr);
  while (!waited.has_value() && waited.error() == EINTR)
    waited = LIBC_NAMESPACE::linux_syscalls::wait4(static_cast<pid_t>(pid),
                                                   &status, 0, nullptr);
  ASSERT_TRUE(waited.has_value());
  ASSERT_EQ(waited.value(), static_cast<pid_t>(pid));
  ASSERT_EQ(WTERMSIG(status), 0);
  int code = WEXITSTATUS(status);
  if (code != SECCOMP_UNAVAILABLE_EXIT)
    ASSERT_EQ(code, 0);
}
#endif // __x86_64__ || __aarch64__ || (__riscv && __riscv_xlen == 64)
#endif // __linux__
