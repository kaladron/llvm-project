//===-- unit tests for linux's timeout utilities --------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "hdr/time_macros.h"
#include "hdr/types/clockid_t.h"
#include "hdr/types/struct_timespec.h"
#include "hdr/types/time_t.h"
#include "src/__support/CPP/expected.h"
#include "src/__support/CPP/limits.h"
#include "src/__support/time/abs_timeout.h"
#include "src/__support/time/clock_conversion.h"
#include "src/__support/time/clock_conversion_math.h"
#include "src/__support/time/clock_gettime.h"
#include "src/__support/time/monotonicity.h"
#include "src/__support/time/units.h"
#include "test/UnitTest/Test.h"

template <class T, class E>
using expected = LIBC_NAMESPACE::cpp::expected<T, E>;
using AbsTimeout = LIBC_NAMESPACE::internal::AbsTimeout;

TEST(LlvmLibcSupportLinuxTimeoutTest, NegativeSecond) {
  timespec ts = {-1, 0};
  expected<AbsTimeout, AbsTimeout::Error> result =
      AbsTimeout::from_timespec(ts, false);
  ASSERT_FALSE(result.has_value());
  ASSERT_EQ(result.error(), AbsTimeout::Error::BeforeEpoch);
}

TEST(LlvmLibcSupportLinuxTimeoutTest, OverflowNano) {
  using namespace LIBC_NAMESPACE::time_units;
  timespec ts = {0, 2_s_ns};
  expected<AbsTimeout, AbsTimeout::Error> result =
      AbsTimeout::from_timespec(ts, false);
  ASSERT_FALSE(result.has_value());
  ASSERT_EQ(result.error(), AbsTimeout::Error::Invalid);
}

TEST(LlvmLibcSupportLinuxTimeoutTest, UnderflowNano) {
  timespec ts = {0, -1};
  expected<AbsTimeout, AbsTimeout::Error> result =
      AbsTimeout::from_timespec(ts, false);
  ASSERT_FALSE(result.has_value());
  ASSERT_EQ(result.error(), AbsTimeout::Error::Invalid);
}

TEST(LlvmLibcSupportLinuxTimeoutTest, NoChangeIfClockIsMonotonic) {
  timespec ts = {10000, 0};
  expected<AbsTimeout, AbsTimeout::Error> result =
      AbsTimeout::from_timespec(ts, false);
  ASSERT_TRUE(result.has_value());
  ensure_monotonicity(*result);
  ASSERT_FALSE(result->is_realtime());
  ASSERT_EQ(result->get_timespec().tv_sec, static_cast<time_t>(10000));
  ASSERT_EQ(result->get_timespec().tv_nsec,
            static_cast<decltype(result->get_timespec().tv_nsec)>(0));
}

TEST(LlvmLibcSupportLinuxTimeoutTest, ValidAfterConversion) {
  timespec ts{};
  ASSERT_TRUE(
      LIBC_NAMESPACE::internal::clock_gettime(CLOCK_REALTIME, &ts).has_value());
  expected<AbsTimeout, AbsTimeout::Error> result =
      AbsTimeout::from_timespec(ts, true);
  ASSERT_TRUE(result.has_value());
  ensure_monotonicity(*result);
  ASSERT_FALSE(result->is_realtime());
  ASSERT_TRUE(
      AbsTimeout::from_timespec(result->get_timespec(), false).has_value());

  // Epoch-zero realtime deadline clamps cleanly to monotonic epoch (0, 0).
  expected<AbsTimeout, AbsTimeout::Error> rt_epoch =
      AbsTimeout::from_timespec(timespec{0, 0}, /*realtime=*/true);
  ASSERT_TRUE(rt_epoch.has_value());
  ensure_monotonicity(*rt_epoch);
  ASSERT_FALSE(rt_epoch->is_realtime());
  EXPECT_EQ(rt_epoch->get_timespec().tv_sec, static_cast<time_t>(0));
  EXPECT_EQ(rt_epoch->get_timespec().tv_nsec,
            static_cast<decltype(rt_epoch->get_timespec().tv_nsec)>(0));
}

TEST(LlvmLibcSupportLinuxTimeoutTest, ConvertClockOverflowAndSaturation) {
  using namespace LIBC_NAMESPACE::time_units;
  using NsecT = decltype(timespec::tv_nsec);
  constexpr time_t TIME_MAX =
      LIBC_NAMESPACE::cpp::numeric_limits<time_t>::max();
  constexpr time_t TIME_MIN =
      LIBC_NAMESPACE::cpp::numeric_limits<time_t>::min();
  constexpr NsecT MAX_NSEC = static_cast<NsecT>(1_s_ns - 1);

  // Compile-time constexpr checks.
  constexpr timespec C_SAT_HI =
      LIBC_NAMESPACE::internal::convert_clock_timespec(
          timespec{TIME_MAX, 500000000}, timespec{100, 0}, timespec{200, 0});
  static_assert(C_SAT_HI.tv_sec == TIME_MAX && C_SAT_HI.tv_nsec == MAX_NSEC);

  constexpr timespec C_SAT_LO =
      LIBC_NAMESPACE::internal::convert_clock_timespec(
          timespec{TIME_MIN, 0}, timespec{1000, 500000000}, timespec{10, 0});
  static_assert(C_SAT_LO.tv_sec == TIME_MIN && C_SAT_LO.tv_nsec == 0);

  // Runtime table (non-constant loop exercises every runtime branch and
  // saturation boundary rather than letting constexpr folding elide calls).
  struct Case {
    timespec input;
    timespec from_time;
    timespec to_time;
    timespec expected;
  };
  const Case cases[] = {
      // Positive overflow with hi == 0 and lo > TIME_MAX.
      {timespec{TIME_MAX, 500000000}, timespec{100, 0}, timespec{200, 0},
       timespec{TIME_MAX, MAX_NSEC}},
      // Positive overflow with hi > 0 (wraps 64-bit lo past UINT64_MAX).
      {timespec{TIME_MAX, 0}, timespec{TIME_MIN, 0}, timespec{TIME_MAX, 0},
       timespec{TIME_MAX, MAX_NSEC}},
      // Nanosecond carry at TIME_MAX saturates rather than overflowing.
      {timespec{TIME_MAX, 800000000}, timespec{100, 100000000},
       timespec{100, 500000000}, timespec{TIME_MAX, MAX_NSEC}},
      // Negative underflow with hi == -1 and lo < TIME_MIN.
      {timespec{TIME_MIN, 0}, timespec{1000, 500000000}, timespec{10, 0},
       timespec{TIME_MIN, 0}},
      // Negative underflow with hi < -1.
      {timespec{TIME_MIN, 0}, timespec{TIME_MAX, 0}, timespec{TIME_MIN, 0},
       timespec{TIME_MIN, 0}},
      // Exact TIME_MIN without underflow (hi == -1, lo == TIME_MIN).
      {timespec{TIME_MIN, 500000000}, timespec{10, 0}, timespec{10, 0},
       timespec{TIME_MIN, 500000000}},
      // Exact TIME_MAX without overflow (hi == 0, lo == TIME_MAX).
      {timespec{TIME_MAX, MAX_NSEC}, timespec{50, 0}, timespec{50, 0},
       timespec{TIME_MAX, MAX_NSEC}},
      // Exact negative result and negative from_time (signed add/sub paths).
      {timespec{-10, 200000000}, timespec{5, 0}, timespec{1, 0},
       timespec{-14, 200000000}},
      {timespec{10, 0}, timespec{-5, 0}, timespec{2, 0}, timespec{17, 0}},
      // Large non-overflowing input with nanosecond borrow.
      {timespec{TIME_MAX, 200000000}, timespec{1000, 500000000},
       timespec{100, 100000000},
       timespec{static_cast<time_t>(TIME_MAX - 901), 800000000}},
      // Non-overflowing nanosecond carry (+1s).
      {timespec{10, 800000000}, timespec{5, 200000000}, timespec{20, 600000000},
       timespec{26, 200000000}},
  };
  for (const Case &c : cases) {
    timespec out = LIBC_NAMESPACE::internal::convert_clock_timespec(
        c.input, c.from_time, c.to_time);
    EXPECT_EQ(out.tv_sec, c.expected.tv_sec);
    EXPECT_EQ(out.tv_nsec, c.expected.tv_nsec);
  }
}

TEST(LlvmLibcSupportLinuxTimeoutTest, ConvertClockFailureAndTimeoutStatus) {
  constexpr clockid_t INVALID_CLOCK = static_cast<clockid_t>(-1);
  EXPECT_FALSE(LIBC_NAMESPACE::internal::convert_clock(
                   timespec{100, 0}, INVALID_CLOCK, CLOCK_MONOTONIC)
                   .has_value());
  EXPECT_FALSE(LIBC_NAMESPACE::internal::convert_clock(
                   timespec{100, 0}, CLOCK_REALTIME, INVALID_CLOCK)
                   .has_value());

  timespec mono_now{};
  ASSERT_TRUE(
      LIBC_NAMESPACE::internal::clock_gettime(CLOCK_MONOTONIC, &mono_now)
          .has_value());
  EXPECT_TRUE(LIBC_NAMESPACE::internal::convert_clock(mono_now, CLOCK_MONOTONIC,
                                                      CLOCK_REALTIME)
                  .has_value());

  // Expired monotonic and realtime deadlines.
  auto expired_mono =
      AbsTimeout::from_timespec(timespec{0, 0}, /*realtime=*/false);
  ASSERT_TRUE(expired_mono.has_value());
  EXPECT_EQ(LIBC_NAMESPACE::internal::check_timeout_status(*expired_mono),
            LIBC_NAMESPACE::internal::TimeoutCheck::Expired);

  auto expired_rt =
      AbsTimeout::from_timespec(timespec{0, 0}, /*realtime=*/true);
  ASSERT_TRUE(expired_rt.has_value());
  EXPECT_EQ(LIBC_NAMESPACE::internal::check_timeout_status(*expired_rt),
            LIBC_NAMESPACE::internal::TimeoutCheck::Expired);

  // Active monotonic and realtime deadlines.
  timespec future_mono = mono_now;
  future_mono.tv_sec += 60;
  auto active_mono = AbsTimeout::from_timespec(future_mono, /*realtime=*/false);
  ASSERT_TRUE(active_mono.has_value());
  EXPECT_EQ(LIBC_NAMESPACE::internal::check_timeout_status(*active_mono),
            LIBC_NAMESPACE::internal::TimeoutCheck::Active);

  timespec rt_now{};
  ASSERT_TRUE(LIBC_NAMESPACE::internal::clock_gettime(CLOCK_REALTIME, &rt_now)
                  .has_value());
  timespec future_rt = rt_now;
  future_rt.tv_sec += 60;
  auto active_rt = AbsTimeout::from_timespec(future_rt, /*realtime=*/true);
  ASSERT_TRUE(active_rt.has_value());
  EXPECT_EQ(LIBC_NAMESPACE::internal::check_timeout_status(*active_rt),
            LIBC_NAMESPACE::internal::TimeoutCheck::Active);

  // Same-second nanosecond comparison (expired vs active within the same sec).
  ASSERT_TRUE(
      LIBC_NAMESPACE::internal::clock_gettime(CLOCK_MONOTONIC, &mono_now)
          .has_value());
  auto same_sec_past = AbsTimeout::from_timespec(timespec{mono_now.tv_sec, 0},
                                                 /*realtime=*/false);
  ASSERT_TRUE(same_sec_past.has_value());
  EXPECT_EQ(LIBC_NAMESPACE::internal::check_timeout_status(*same_sec_past),
            LIBC_NAMESPACE::internal::TimeoutCheck::Expired);

  if (mono_now.tv_nsec < 950'000'000L) {
    auto same_sec_future = AbsTimeout::from_timespec(
        timespec{mono_now.tv_sec, 999'999'999L}, /*realtime=*/false);
    ASSERT_TRUE(same_sec_future.has_value());
    EXPECT_EQ(LIBC_NAMESPACE::internal::check_timeout_status(*same_sec_future),
              LIBC_NAMESPACE::internal::TimeoutCheck::Active);
  }
}
