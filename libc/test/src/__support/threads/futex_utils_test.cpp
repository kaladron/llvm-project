//===-- Unittests for futex utilities -------------------------------------===//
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
#include "src/__support/OSUtil/linux/syscall_wrappers/clock_gettime.h"
#include "src/__support/OSUtil/linux/syscall_wrappers/nanosleep.h"
#include "src/__support/OSUtil/linux/syscall_wrappers/wait4.h"
#include "src/__support/OSUtil/syscall.h"
#include "src/__support/error_or.h"
#include "src/__support/time/abs_timeout.h"
#include <linux/filter.h>
#include <linux/futex.h>
#include <linux/prctl.h>
#include <linux/seccomp.h>
#include <sys/syscall.h>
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
static constexpr sock_filter make_bpf_stmt(uint16_t code, uint32_t k) {
  return sock_filter{code, 0, 0, k};
}

static constexpr sock_filter make_bpf_jump(uint16_t code, uint32_t k,
                                           uint8_t jt, uint8_t jf) {
  return sock_filter{code, jt, jf, k};
}

static bool read_clock_ts(clockid_t clk, timespec &out) {
#if defined(SYS_clock_gettime64)
  __kernel_timespec kts{};
  if (!LIBC_NAMESPACE::linux_syscalls::clock_gettime(clk, &kts).has_value())
    return false;
  out.tv_sec = static_cast<time_t>(kts.tv_sec);
  out.tv_nsec = static_cast<decltype(out.tv_nsec)>(kts.tv_nsec);
  return true;
#else
  return LIBC_NAMESPACE::linux_syscalls::clock_gettime(clk, &out).has_value();
#endif
}

static timespec read_futex_timespec(const void *ts) {
#if defined(SYS_futex_time64)
  if constexpr (!(sizeof(timespec) == sizeof(__kernel_timespec) &&
                  sizeof(timespec::tv_sec) ==
                      sizeof(__kernel_timespec::tv_sec) &&
                  sizeof(timespec::tv_nsec) ==
                      sizeof(__kernel_timespec::tv_nsec))) {
    const auto *kts = static_cast<const __kernel_timespec *>(ts);
    timespec out{};
    out.tv_sec = static_cast<time_t>(kts->tv_sec);
    out.tv_nsec = static_cast<decltype(out.tv_nsec)>(kts->tv_nsec);
    return out;
  }
#endif
  return *static_cast<const timespec *>(ts);
}

// Single reusable syscall hook functor so all unit test cases share one
// template instantiation of Futex::wait_*_with_syscall() for clean coverage.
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

TEST(LlvmLibcSupportThreadsFutexUtilsTest, BestEffortHelpersSmokeTest) {
  LIBC_NAMESPACE::Futex word(1);
  // Mismatched expected value returns immediately without blocking.
  word.wait_best_effort(0);
  word.wake_one();
  word.wake_all();
  EXPECT_FALSE(LIBC_NAMESPACE::Futex::is_timed_wait_fallback_active());
}

TEST(LlvmLibcSupportThreadsFutexUtilsTest, WaitUntimedOutcomeAndYieldHelper) {
  // Value mismatch returns ValueChanged without invoking the syscall.
  LIBC_NAMESPACE::Futex f(2u);
  int calls = 0;
  auto count_ok = [&](long, void *, uint32_t, uint32_t, const void *, void *,
                      uint32_t) -> int {
    ++calls;
    return 0;
  };
  auto mismatch = f.wait_untimed_outcome_with_syscall(
      /*expected=*/1u, /*is_shared=*/false,
      LIBC_NAMESPACE::FutexSigAction::Restart, make_fake_syscall(count_ok));
  ASSERT_TRUE(mismatch.has_value());
  ASSERT_EQ(mismatch.value(), LIBC_NAMESPACE::FutexWaitOutcome::ValueChanged);
  ASSERT_EQ(calls, 0);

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
  auto eintr_exit = f.wait_untimed_outcome_with_syscall(
      /*expected=*/1u, /*is_shared=*/false,
      LIBC_NAMESPACE::FutexSigAction::Exit, make_fake_syscall(fn_eintr_exit));
  ASSERT_FALSE(eintr_exit.has_value());
  ASSERT_EQ(eintr_exit.error(), EINTR);
  ASSERT_EQ(calls, 1);

  // EINTR + Restart retries until woken by kernel (0 -> WokenByKernel).
  calls = 0;
  auto fn_eintr_restart = [&](long, void *, uint32_t op, uint32_t,
                              const void *to, void *, uint32_t) -> int {
    ++calls;
    if (op != FUTEX_WAIT || to != nullptr)
      return -EINVAL;
    return calls < 3 ? -EINTR : 0;
  };
  auto eintr_restart = f.wait_untimed_outcome_with_syscall(
      /*expected=*/1u, /*is_shared=*/true,
      LIBC_NAMESPACE::FutexSigAction::Restart,
      make_fake_syscall(fn_eintr_restart));
  ASSERT_TRUE(eintr_restart.has_value());
  ASSERT_EQ(eintr_restart.value(),
            LIBC_NAMESPACE::FutexWaitOutcome::WokenByKernel);
  ASSERT_EQ(calls, 3);

  // EAGAIN maps to ValueChanged.
  auto fn_eagain = [](long, void *, uint32_t, uint32_t, const void *, void *,
                      uint32_t) -> int { return -EAGAIN; };
  auto eagain = f.wait_untimed_outcome_with_syscall(
      /*expected=*/1u, /*is_shared=*/false,
      LIBC_NAMESPACE::FutexSigAction::Restart, make_fake_syscall(fn_eagain));
  ASSERT_TRUE(eagain.has_value());
  ASSERT_EQ(eagain.value(), LIBC_NAMESPACE::FutexWaitOutcome::ValueChanged);

  // Unexpected error propagates directly for caller-managed backoff.
  auto fn_eperm = [](long, void *, uint32_t, uint32_t, const void *, void *,
                     uint32_t) -> int { return -EPERM; };
  auto eperm = f.wait_untimed_outcome_with_syscall(
      /*expected=*/1u, /*is_shared=*/false,
      LIBC_NAMESPACE::FutexSigAction::Restart, make_fake_syscall(fn_eperm));
  ASSERT_FALSE(eperm.has_value());
  ASSERT_EQ(eperm.error(), EPERM);

  // Exercise Futex::yield_on_unexpected_error() across success, excluded
  // errors (ETIMEDOUT, EINTR), and unexpected errors (EPERM).
  LIBC_NAMESPACE::Futex::yield_on_unexpected_error(eagain);
  LIBC_NAMESPACE::Futex::yield_on_unexpected_error(
      LIBC_NAMESPACE::Error(ETIMEDOUT));
  LIBC_NAMESPACE::Futex::yield_on_unexpected_error(
      LIBC_NAMESPACE::Error(EINTR));
  LIBC_NAMESPACE::Futex::yield_on_unexpected_error(eperm);
}

TEST(LlvmLibcSupportThreadsFutexUtilsTest, WaitOutcomeDirectPaths) {
  LIBC_NAMESPACE::Futex f(1u);
  LIBC_NAMESPACE::cpp::Atomic<int> latch{0};

  // Untimed wait_outcome_with_syscall delegates to plain FUTEX_WAIT[_PRIVATE].
  uint32_t seen_op = 0;
  auto fn_untimed = [&](long, void *, uint32_t op, uint32_t, const void *to,
                        void *, uint32_t val3) -> int {
    seen_op = op;
    return (to == nullptr && val3 == 0u) ? 0 : -EINVAL;
  };
  auto untimed = f.wait_outcome_with_syscall(
      1u, LIBC_NAMESPACE::cpp::nullopt, /*is_shared=*/false,
      LIBC_NAMESPACE::FutexSigAction::Restart, make_fake_syscall(fn_untimed),
      &latch);
  ASSERT_TRUE(untimed.has_value());
  EXPECT_EQ(untimed.value(), LIBC_NAMESPACE::FutexWaitOutcome::WokenByKernel);
  EXPECT_EQ(seen_op, static_cast<uint32_t>(FUTEX_WAIT_PRIVATE));

  timespec mono_ts{};
  ASSERT_TRUE(read_clock_ts(CLOCK_MONOTONIC, mono_ts));
  mono_ts.tv_sec += 10;
  auto mono_dl = LIBC_NAMESPACE::internal::AbsTimeout::from_timespec(
      mono_ts, /*realtime=*/false);
  ASSERT_TRUE(mono_dl.has_value());

  // Value mismatch before syscall returns ValueChanged without syscall.
  int calls = 0;
  auto fn_count_ok = [&](long, void *, uint32_t, uint32_t, const void *, void *,
                         uint32_t) -> int {
    ++calls;
    return 0;
  };
  auto mismatch =
      f.wait_outcome_with_syscall(2u, *mono_dl, /*is_shared=*/false,
                                  LIBC_NAMESPACE::FutexSigAction::Restart,
                                  make_fake_syscall(fn_count_ok), &latch);
  ASSERT_TRUE(mismatch.has_value());
  EXPECT_EQ(mismatch.value(), LIBC_NAMESPACE::FutexWaitOutcome::ValueChanged);
  EXPECT_EQ(calls, 0);

  // Timed EINTR Restart -> WokenByKernel on shared realtime deadline.
  timespec rt_ts{};
  ASSERT_TRUE(read_clock_ts(CLOCK_REALTIME, rt_ts));
  rt_ts.tv_sec += 10;
  auto rt_dl = LIBC_NAMESPACE::internal::AbsTimeout::from_timespec(
      rt_ts, /*realtime=*/true);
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
  auto rt_woken = f.wait_outcome_with_syscall(
      1u, *rt_dl, /*is_shared=*/true, LIBC_NAMESPACE::FutexSigAction::Restart,
      make_fake_syscall(fn_rt), &latch);
  ASSERT_TRUE(rt_woken.has_value());
  EXPECT_EQ(rt_woken.value(), LIBC_NAMESPACE::FutexWaitOutcome::WokenByKernel);
  EXPECT_EQ(calls, 2);

  // Timed EINTR Exit surfaces EINTR immediately.
  auto fn_eintr = [](long, void *, uint32_t, uint32_t, const void *, void *,
                     uint32_t) -> int { return -EINTR; };
  auto timed_eintr = f.wait_outcome_with_syscall(
      1u, *mono_dl, /*is_shared=*/false, LIBC_NAMESPACE::FutexSigAction::Exit,
      make_fake_syscall(fn_eintr), &latch);
  ASSERT_FALSE(timed_eintr.has_value());
  EXPECT_EQ(timed_eintr.error(), EINTR);

  // Timed EAGAIN maps to ValueChanged.
  auto fn_eagain = [](long, void *, uint32_t, uint32_t, const void *, void *,
                      uint32_t) -> int { return -EAGAIN; };
  auto timed_eagain =
      f.wait_outcome_with_syscall(1u, *mono_dl, /*is_shared=*/false,
                                  LIBC_NAMESPACE::FutexSigAction::Restart,
                                  make_fake_syscall(fn_eagain), &latch);
  ASSERT_TRUE(timed_eagain.has_value());
  EXPECT_EQ(timed_eagain.value(),
            LIBC_NAMESPACE::FutexWaitOutcome::ValueChanged);

  // Non-EPERM/ENOSYS error propagates without setting the latch.
  auto fn_einval = [](long, void *, uint32_t, uint32_t, const void *, void *,
                      uint32_t) -> int { return -EINVAL; };
  auto timed_einval =
      f.wait_outcome_with_syscall(1u, *mono_dl, /*is_shared=*/false,
                                  LIBC_NAMESPACE::FutexSigAction::Restart,
                                  make_fake_syscall(fn_einval), &latch);
  ASSERT_FALSE(timed_einval.has_value());
  EXPECT_EQ(timed_einval.error(), EINVAL);
  EXPECT_EQ(latch.load(LIBC_NAMESPACE::cpp::MemoryOrder::RELAXED), 0);

  // Null latch pointer still falls back cleanly on -EPERM.
  int fb_calls = 0;
  auto fn_null_latch = [&](long, void *, uint32_t op, uint32_t, const void *,
                           void *, uint32_t) -> int {
    ++fb_calls;
    if (op == FUTEX_WAIT_BITSET_PRIVATE)
      return -EPERM;
    return 0;
  };
  auto null_latch_fb =
      f.wait_outcome_with_syscall(1u, *mono_dl, /*is_shared=*/false,
                                  LIBC_NAMESPACE::FutexSigAction::Restart,
                                  make_fake_syscall(fn_null_latch), nullptr);
  ASSERT_TRUE(null_latch_fb.has_value());
  EXPECT_EQ(null_latch_fb.value(),
            LIBC_NAMESPACE::FutexWaitOutcome::WokenByKernel);
  EXPECT_EQ(fb_calls, 2);
}

// Fall back from FUTEX_WAIT_BITSET to relative FUTEX_WAIT when seccomp rejects
// FUTEX_WAIT_BITSET with EPERM/ENOSYS, latch the rejecting errno after one
// probe, and exercise both CLOCK_MONOTONIC and CLOCK_REALTIME deadlines,
// repeated EINTR monotonic budget enforcement, and early-slice ETIMEDOUT
// re-checking.
TEST(LlvmLibcSupportThreadsFutexUtilsTest,
     WaitTimedFallsBackToRelativeWaitOnBitsetSeccomp) {
  auto make_future_deadline = [](clockid_t clk, int64_t delta_ns,
                                 bool realtime) {
    timespec now{};
    EXPECT_TRUE(read_clock_ts(clk, now));
    int64_t total_ns = static_cast<int64_t>(now.tv_nsec) + delta_ns;
    now.tv_sec += static_cast<time_t>(total_ns / 1'000'000'000LL);
    now.tv_nsec =
        static_cast<decltype(now.tv_nsec)>(total_ns % 1'000'000'000LL);
    return LIBC_NAMESPACE::internal::AbsTimeout::from_timespec(now, realtime);
  };

  const int errs[2] = {-EPERM, -ENOSYS};
  for (int err : errs) {
    auto dl1 = make_future_deadline(CLOCK_MONOTONIC, 25'000'000LL,
                                    /*realtime=*/false);
    ASSERT_TRUE(dl1.has_value());

    LIBC_NAMESPACE::Futex f(1u);
    LIBC_NAMESPACE::cpp::Atomic<int> bitset_rejected{0};
    int bitset_calls = 0;
    int plain_calls = 0;
    auto do_sys = [&](long nr, void *addr, uint32_t op, uint32_t val,
                      const void *ts, void *addr2, uint32_t bitset) -> int {
      if ((op & ~static_cast<uint32_t>(FUTEX_CLOCK_REALTIME)) ==
          FUTEX_WAIT_BITSET_PRIVATE) {
        ++bitset_calls;
        return err;
      }
      ++plain_calls;
      return LIBC_NAMESPACE::syscall_impl<int>(nr, addr, op, val, ts, addr2,
                                               bitset);
    };
    auto res = f.wait_outcome_with_syscall(
        1u, *dl1, /*is_shared=*/false, LIBC_NAMESPACE::FutexSigAction::Restart,
        make_fake_syscall(do_sys), &bitset_rejected);
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(res.error(), ETIMEDOUT);
    EXPECT_EQ(bitset_calls, 1);
    EXPECT_GE(plain_calls, 1);
    EXPECT_EQ(bitset_rejected.load(LIBC_NAMESPACE::cpp::MemoryOrder::RELAXED),
              -err);

    // A subsequent call with a fresh deadline and the same latch must skip
    // FUTEX_WAIT_BITSET and go straight to plain FUTEX_WAIT.
    auto dl2 = make_future_deadline(CLOCK_MONOTONIC, 25'000'000LL,
                                    /*realtime=*/false);
    ASSERT_TRUE(dl2.has_value());
    int plain_before = plain_calls;
    auto res2 = f.wait_outcome_with_syscall(
        1u, *dl2, /*is_shared=*/false, LIBC_NAMESPACE::FutexSigAction::Restart,
        make_fake_syscall(do_sys), &bitset_rejected);
    ASSERT_FALSE(res2.has_value());
    EXPECT_EQ(res2.error(), ETIMEDOUT);
    EXPECT_EQ(bitset_calls, 1);
    EXPECT_GT(plain_calls, plain_before);

    // CLOCK_REALTIME timeout through the latched relative fallback must also
    // succeed without probing FUTEX_WAIT_BITSET.
    auto rt_dl = make_future_deadline(CLOCK_REALTIME, 25'000'000LL,
                                      /*realtime=*/true);
    ASSERT_TRUE(rt_dl.has_value());
    int rt_plain_before = plain_calls;
    auto rt_res = f.wait_outcome_with_syscall(
        1u, *rt_dl, /*is_shared=*/false,
        LIBC_NAMESPACE::FutexSigAction::Restart, make_fake_syscall(do_sys),
        &bitset_rejected);
    ASSERT_FALSE(rt_res.has_value());
    EXPECT_EQ(rt_res.error(), ETIMEDOUT);
    EXPECT_EQ(bitset_calls, 1);
    EXPECT_GT(plain_calls, rt_plain_before);

    // Already-expired epoch {0, 0} deadline hits now.tv_sec > ts.tv_sec
    // immediately without issuing any futex syscall.
    auto expired_dl = LIBC_NAMESPACE::internal::AbsTimeout::from_timespec(
        timespec{0, 0}, /*realtime=*/false);
    ASSERT_TRUE(expired_dl.has_value());
    int exp_plain_before = plain_calls;
    auto exp_res = f.wait_outcome_with_syscall(
        1u, *expired_dl, /*is_shared=*/false,
        LIBC_NAMESPACE::FutexSigAction::Restart, make_fake_syscall(do_sys),
        &bitset_rejected);
    ASSERT_FALSE(exp_res.has_value());
    EXPECT_EQ(exp_res.error(), ETIMEDOUT);
    EXPECT_EQ(plain_calls, exp_plain_before);
  }

  // Fallback -EINTR handling: Exit surfaces EINTR immediately; Restart tracks
  // the remaining deadline budget across repeated -EINTR until ETIMEDOUT.
  {
    LIBC_NAMESPACE::Futex f(1u);
    LIBC_NAMESPACE::cpp::Atomic<int> latched{EPERM};
    int eintr_calls = 0;
    auto dl_exit = make_future_deadline(CLOCK_MONOTONIC, 500'000'000LL,
                                        /*realtime=*/false);
    ASSERT_TRUE(dl_exit.has_value());
    auto fn_eintr_exit = [&](long, void *, uint32_t, uint32_t, const void *,
                             void *, uint32_t) -> int {
      ++eintr_calls;
      return -EINTR;
    };
    auto res_exit = f.wait_outcome_with_syscall(
        1u, *dl_exit, /*is_shared=*/false, LIBC_NAMESPACE::FutexSigAction::Exit,
        make_fake_syscall(fn_eintr_exit), &latched);
    ASSERT_FALSE(res_exit.has_value());
    EXPECT_EQ(res_exit.error(), EINTR);
    EXPECT_EQ(eintr_calls, 1);

    int restart_calls = 0;
    auto dl_restart = make_future_deadline(CLOCK_MONOTONIC, 60'000'000LL,
                                           /*realtime=*/false);
    ASSERT_TRUE(dl_restart.has_value());
    auto fn_eintr_restart = [&](long, void *, uint32_t, uint32_t, const void *,
                                void *, uint32_t) -> int {
      ++restart_calls;
      if (restart_calls > 100)
        return -EIO;
      timespec nap{0, 10'000'000L};
      (void)LIBC_NAMESPACE::linux_syscalls::nanosleep(&nap, nullptr);
      return -EINTR;
    };
    auto res_restart = f.wait_outcome_with_syscall(
        1u, *dl_restart, /*is_shared=*/false,
        LIBC_NAMESPACE::FutexSigAction::Restart,
        make_fake_syscall(fn_eintr_restart), &latched);
    ASSERT_FALSE(res_restart.has_value());
    EXPECT_EQ(res_restart.error(), ETIMEDOUT);
    EXPECT_GE(restart_calls, 2);
  }

  // Relative ETIMEDOUT returned before the absolute deadline (e.g., sliced
  // wait or backward CLOCK_REALTIME step) must re-check the clock and continue
  // waiting rather than returning ETIMEDOUT prematurely.
  {
    LIBC_NAMESPACE::Futex f(1u);
    LIBC_NAMESPACE::cpp::Atomic<int> latched{EPERM};
    int slice_calls = 0;
    auto dl = make_future_deadline(CLOCK_REALTIME, 500'000'000LL,
                                   /*realtime=*/true);
    ASSERT_TRUE(dl.has_value());
    auto fn_slice = [&](long, void *, uint32_t, uint32_t, const void *, void *,
                        uint32_t) -> int {
      ++slice_calls;
      return slice_calls == 1 ? -ETIMEDOUT : 0;
    };
    auto res = f.wait_outcome_with_syscall(
        1u, *dl, /*is_shared=*/false, LIBC_NAMESPACE::FutexSigAction::Restart,
        make_fake_syscall(fn_slice), &latched);
    ASSERT_TRUE(res.has_value());
    EXPECT_EQ(res.value(), LIBC_NAMESPACE::FutexWaitOutcome::WokenByKernel);
    EXPECT_EQ(slice_calls, 2);
  }

  // Fallback caps slices > 1 s to {1, 0}, propagates WokenByKernel,
  // propagates ValueChanged on -EAGAIN or pre-check mismatch, and propagates
  // unexpected errors (e.g., -EINVAL).
  {
    LIBC_NAMESPACE::Futex f(1u);
    LIBC_NAMESPACE::cpp::Atomic<int> latched{EPERM};
    auto far_dl = make_future_deadline(CLOCK_MONOTONIC, 2'500'000'000LL,
                                       /*realtime=*/false);
    ASSERT_TRUE(far_dl.has_value());

    bool saw_1s_cap = false;
    auto fn_wake = [&](long, void *, uint32_t op, uint32_t, const void *ts,
                       void *, uint32_t) -> int {
      EXPECT_EQ(op, static_cast<uint32_t>(FUTEX_WAIT_PRIVATE));
      if (ts != nullptr) {
        timespec kts = read_futex_timespec(ts);
        if (kts.tv_sec == 1 && kts.tv_nsec == 0)
          saw_1s_cap = true;
      }
      return 0;
    };
    auto res_wake =
        f.wait_outcome_with_syscall(1u, *far_dl, /*is_shared=*/false,
                                    LIBC_NAMESPACE::FutexSigAction::Restart,
                                    make_fake_syscall(fn_wake), &latched);
    ASSERT_TRUE(res_wake.has_value());
    EXPECT_EQ(res_wake.value(),
              LIBC_NAMESPACE::FutexWaitOutcome::WokenByKernel);
    EXPECT_TRUE(saw_1s_cap);

    auto fn_eagain = [](long, void *, uint32_t, uint32_t, const void *, void *,
                        uint32_t) -> int { return -EAGAIN; };
    auto res_eagain =
        f.wait_outcome_with_syscall(1u, *far_dl, /*is_shared=*/true,
                                    LIBC_NAMESPACE::FutexSigAction::Restart,
                                    make_fake_syscall(fn_eagain), &latched);
    ASSERT_TRUE(res_eagain.has_value());
    EXPECT_EQ(res_eagain.value(),
              LIBC_NAMESPACE::FutexWaitOutcome::ValueChanged);

    auto fn_einval = [](long, void *, uint32_t, uint32_t, const void *, void *,
                        uint32_t) -> int { return -EINVAL; };
    auto res_err =
        f.wait_outcome_with_syscall(1u, *far_dl, /*is_shared=*/false,
                                    LIBC_NAMESPACE::FutexSigAction::Restart,
                                    make_fake_syscall(fn_einval), &latched);
    ASSERT_FALSE(res_err.has_value());
    EXPECT_EQ(res_err.error(), EINVAL);

    auto res_changed =
        f.wait_outcome_with_syscall(2u, *far_dl, /*is_shared=*/false,
                                    LIBC_NAMESPACE::FutexSigAction::Restart,
                                    make_fake_syscall(fn_einval), &latched);
    ASSERT_TRUE(res_changed.has_value());
    EXPECT_EQ(res_changed.value(),
              LIBC_NAMESPACE::FutexWaitOutcome::ValueChanged);
  }
}

#if defined(__x86_64__) || defined(__aarch64__) ||                             \
    (defined(__riscv) && __riscv_xlen == 64)
// When both FUTEX_WAIT_BITSET and raw SYS_clock_gettime are rejected by
// seccomp, wait_outcome_with_syscall() must sleep a bounded 10 ms blind
// relative FUTEX_WAIT slice and return BlindSliceExpired so callers can
// re-check the deadline via vDSO rather than spinning on sched_yield(), while
// still propagating EPERM/ENOSYS if FUTEX_WAIT itself fails.
TEST(LlvmLibcSupportThreadsFutexUtilsTest,
     WaitTimedBlindSliceWhenRawClockSyscallBlocked) {
  constexpr int SECCOMP_UNAVAILABLE_EXIT = 77;
#ifdef SYS_fork
  long pid = LIBC_NAMESPACE::syscall_impl<long>(SYS_fork);
#elif defined(SYS_clone)
  long pid = LIBC_NAMESPACE::syscall_impl<long>(SYS_clone, SIGCHLD, 0);
#endif
  ASSERT_GE(pid, 0L);
  if (pid == 0) {
    timespec now{};
    if (!read_clock_ts(CLOCK_MONOTONIC, now))
      LIBC_NAMESPACE::syscall_impl<long>(SYS_exit_group, 10L);
    now.tv_sec += 1;
    auto dl = LIBC_NAMESPACE::internal::AbsTimeout::from_timespec(
        now, /*realtime=*/false);
    if (!dl.has_value())
      LIBC_NAMESPACE::syscall_impl<long>(SYS_exit_group, 11L);

    // Block raw SYS_clock_gettime (and SYS_clock_gettime64 if defined) with
    // -EPERM inside the child so read_futex_clock() fails.
    if (LIBC_NAMESPACE::syscall_impl<long>(SYS_prctl, PR_SET_NO_NEW_PRIVS, 1L,
                                           0L, 0L, 0L) != 0) {
      LIBC_NAMESPACE::syscall_impl<long>(
          SYS_exit_group, static_cast<long>(SECCOMP_UNAVAILABLE_EXIT));
    }
    constexpr uint32_t NR_OFF =
        static_cast<uint32_t>(__builtin_offsetof(struct seccomp_data, nr));
    struct sock_filter filter[] = {
        make_bpf_stmt(BPF_LD | BPF_W | BPF_ABS, NR_OFF),
#ifdef SYS_clock_gettime64
        make_bpf_jump(BPF_JMP | BPF_JEQ | BPF_K,
                      static_cast<uint32_t>(SYS_clock_gettime64), 1, 0),
#endif
        make_bpf_jump(BPF_JMP | BPF_JEQ | BPF_K,
                      static_cast<uint32_t>(SYS_clock_gettime), 0, 1),
        make_bpf_stmt(BPF_RET | BPF_K,
                      SECCOMP_RET_ERRNO |
                          (static_cast<uint32_t>(EPERM) & SECCOMP_RET_DATA)),
        make_bpf_stmt(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    struct sock_fprog prog{};
    prog.len = static_cast<unsigned short>(sizeof(filter) / sizeof(filter[0]));
    prog.filter = filter;
    if (LIBC_NAMESPACE::syscall_impl<long>(SYS_prctl, PR_SET_SECCOMP,
                                           SECCOMP_MODE_FILTER, &prog, 0L,
                                           0L) != 0) {
      LIBC_NAMESPACE::syscall_impl<long>(
          SYS_exit_group, static_cast<long>(SECCOMP_UNAVAILABLE_EXIT));
    }

    LIBC_NAMESPACE::Futex f(1u);
    LIBC_NAMESPACE::cpp::Atomic<int> latched{EPERM};
    int blind_calls = 0;
    bool saw_10ms_slice = false;
    auto fn_blind = [&](long, void *, uint32_t op, uint32_t, const void *ts,
                        void *, uint32_t) -> int {
      ++blind_calls;
      if (op == FUTEX_WAIT_PRIVATE && ts != nullptr) {
        timespec kts = read_futex_timespec(ts);
        if (kts.tv_sec == 0 && kts.tv_nsec == 10'000'000L)
          saw_10ms_slice = true;
      }
      return -ETIMEDOUT;
    };
    auto res = f.wait_outcome_with_syscall(
        1u, *dl, /*is_shared=*/false, LIBC_NAMESPACE::FutexSigAction::Restart,
        make_fake_syscall(fn_blind), &latched);
    if (!res.has_value() ||
        res.value() != LIBC_NAMESPACE::FutexWaitOutcome::BlindSliceExpired)
      LIBC_NAMESPACE::syscall_impl<long>(SYS_exit_group, 12L);
    if (blind_calls != 1 || !saw_10ms_slice)
      LIBC_NAMESPACE::syscall_impl<long>(SYS_exit_group, 13L);

    // Blind slice returning 0 propagates WokenByKernel.
    auto fn_zero = [](long, void *, uint32_t, uint32_t, const void *, void *,
                      uint32_t) -> int { return 0; };
    auto res_woken = f.wait_outcome_with_syscall(
        1u, *dl, /*is_shared=*/false, LIBC_NAMESPACE::FutexSigAction::Restart,
        make_fake_syscall(fn_zero), &latched);
    if (!res_woken.has_value() ||
        res_woken.value() != LIBC_NAMESPACE::FutexWaitOutcome::WokenByKernel)
      LIBC_NAMESPACE::syscall_impl<long>(SYS_exit_group, 15L);

    // Blind slice returning -EINTR maps to BlindSliceExpired on Restart and
    // EINTR on Exit.
    auto fn_eintr = [](long, void *, uint32_t, uint32_t, const void *, void *,
                       uint32_t) -> int { return -EINTR; };
    auto res_eintr_restart = f.wait_outcome_with_syscall(
        1u, *dl, /*is_shared=*/false, LIBC_NAMESPACE::FutexSigAction::Restart,
        make_fake_syscall(fn_eintr), &latched);
    if (!res_eintr_restart.has_value() ||
        res_eintr_restart.value() !=
            LIBC_NAMESPACE::FutexWaitOutcome::BlindSliceExpired)
      LIBC_NAMESPACE::syscall_impl<long>(SYS_exit_group, 16L);

    auto res_eintr_exit = f.wait_outcome_with_syscall(
        1u, *dl, /*is_shared=*/false, LIBC_NAMESPACE::FutexSigAction::Exit,
        make_fake_syscall(fn_eintr), &latched);
    if (res_eintr_exit.has_value() || res_eintr_exit.error() != EINTR)
      LIBC_NAMESPACE::syscall_impl<long>(SYS_exit_group, 17L);

    // When FUTEX_WAIT itself is also rejected with -EPERM, propagate EPERM
    // (not BlindSliceExpired) so callers fail fast instead of spinning.
    auto fn_eperm = [](long, void *, uint32_t, uint32_t, const void *, void *,
                       uint32_t) -> int { return -EPERM; };
    auto res_fail = f.wait_outcome_with_syscall(
        1u, *dl, /*is_shared=*/false, LIBC_NAMESPACE::FutexSigAction::Restart,
        make_fake_syscall(fn_eperm), &latched);
    if (res_fail.has_value() || res_fail.error() != EPERM)
      LIBC_NAMESPACE::syscall_impl<long>(SYS_exit_group, 14L);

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
  ASSERT_TRUE(WIFEXITED(status));
  int code = WEXITSTATUS(status);
  if (code != SECCOMP_UNAVAILABLE_EXIT)
    ASSERT_EQ(code, 0);
}
#endif // __x86_64__ || __aarch64__ || (__riscv && __riscv_xlen == 64)
#endif // __linux__
