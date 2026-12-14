//===-- unit tests for linux's timeout utilities --------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "hdr/stdint_proxy.h"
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

namespace {

struct Timespec32 {
  int32_t tv_sec;
  int32_t tv_nsec;
};

struct Timespec64 {
  int64_t tv_sec;
  int64_t tv_nsec;
};

template <typename TimespecT> void check_convert_clock_timespec_cases() {
  using namespace LIBC_NAMESPACE::time_units;
  using SecT = decltype(TimespecT::tv_sec);
  using NsecT = decltype(TimespecT::tv_nsec);
  constexpr SecT SEC_MAX = LIBC_NAMESPACE::cpp::numeric_limits<SecT>::max();
  constexpr SecT SEC_MIN = LIBC_NAMESPACE::cpp::numeric_limits<SecT>::min();
  constexpr NsecT MAX_NSEC = static_cast<NsecT>(1_s_ns - 1);

  // Compile-time constexpr checks.
  constexpr TimespecT C_SAT_HI =
      LIBC_NAMESPACE::internal::convert_clock_timespec(
          TimespecT{SEC_MAX, 500000000}, TimespecT{100, 0}, TimespecT{200, 0});
  static_assert(C_SAT_HI.tv_sec == SEC_MAX && C_SAT_HI.tv_nsec == MAX_NSEC);

  constexpr TimespecT C_SAT_LO =
      LIBC_NAMESPACE::internal::convert_clock_timespec(
          TimespecT{SEC_MIN, 0}, TimespecT{1000, 500000000}, TimespecT{10, 0});
  static_assert(C_SAT_LO.tv_sec == SEC_MIN && C_SAT_LO.tv_nsec == 0);

  constexpr TimespecT C_CARRY =
      LIBC_NAMESPACE::internal::convert_clock_timespec(
          TimespecT{10, 800000000}, TimespecT{5, 200000000},
          TimespecT{20, 600000000});
  static_assert(C_CARRY.tv_sec == 26 && C_CARRY.tv_nsec == 200000000);

  constexpr TimespecT C_BORROW =
      LIBC_NAMESPACE::internal::convert_clock_timespec(
          TimespecT{10, 200000000}, TimespecT{5, 800000000},
          TimespecT{20, 100000000});
  static_assert(C_BORROW.tv_sec == 24 && C_BORROW.tv_nsec == 500000000);

  // Runtime table covers the remaining branches and saturation boundaries.
  struct Case {
    TimespecT input;
    TimespecT from_time;
    TimespecT to_time;
    TimespecT expected;
  };
  const Case cases[] = {
      // Positive overflow slightly past SEC_MAX.
      {TimespecT{SEC_MAX, 500000000}, TimespecT{100, 0}, TimespecT{200, 0},
       TimespecT{SEC_MAX, MAX_NSEC}},
      // Extreme positive overflow (3x SEC_MAX range).
      {TimespecT{SEC_MAX, 0}, TimespecT{SEC_MIN, 0}, TimespecT{SEC_MAX, 0},
       TimespecT{SEC_MAX, MAX_NSEC}},
      // Nanosecond carry at SEC_MAX saturates rather than overflowing.
      {TimespecT{SEC_MAX, 800000000}, TimespecT{100, 100000000},
       TimespecT{100, 500000000}, TimespecT{SEC_MAX, MAX_NSEC}},
      // Negative underflow slightly below SEC_MIN.
      {TimespecT{SEC_MIN, 0}, TimespecT{1000, 500000000}, TimespecT{10, 0},
       TimespecT{SEC_MIN, 0}},
      // Extreme negative underflow (3x SEC_MIN range).
      {TimespecT{SEC_MIN, 0}, TimespecT{SEC_MAX, 0}, TimespecT{SEC_MIN, 0},
       TimespecT{SEC_MIN, 0}},
      // Nanosecond borrow at SEC_MIN saturates rather than underflowing.
      {TimespecT{SEC_MIN, 100000000}, TimespecT{100, 500000000},
       TimespecT{100, 200000000}, TimespecT{SEC_MIN, 0}},
      // Exact SEC_MIN without underflow.
      {TimespecT{SEC_MIN, 500000000}, TimespecT{10, 0}, TimespecT{10, 0},
       TimespecT{SEC_MIN, 500000000}},
      // Exact SEC_MAX without overflow.
      {TimespecT{SEC_MAX, MAX_NSEC}, TimespecT{50, 0}, TimespecT{50, 0},
       TimespecT{SEC_MAX, MAX_NSEC}},
      // Exact negative result and negative from_time.
      {TimespecT{-10, 200000000}, TimespecT{5, 0}, TimespecT{1, 0},
       TimespecT{-14, 200000000}},
      {TimespecT{10, 0}, TimespecT{-5, 0}, TimespecT{2, 0}, TimespecT{17, 0}},
      // Large non-overflowing input with nanosecond borrow.
      {TimespecT{SEC_MAX, 200000000}, TimespecT{1000, 500000000},
       TimespecT{100, 100000000},
       TimespecT{static_cast<SecT>(SEC_MAX - 901), 800000000}},
      // Non-overflowing nanosecond carry (+1 s).
      {TimespecT{10, 800000000}, TimespecT{5, 200000000},
       TimespecT{20, 600000000}, TimespecT{26, 200000000}},
      // Extreme nanosecond bounds: maximum positive carry and negative borrow.
      {TimespecT{0, MAX_NSEC}, TimespecT{0, 0}, TimespecT{0, MAX_NSEC},
       TimespecT{1, static_cast<NsecT>(MAX_NSEC - 1)}},
      {TimespecT{1, 0}, TimespecT{0, MAX_NSEC}, TimespecT{0, 0},
       TimespecT{0, 1}},
  };
  for (const Case &c : cases) {
    TimespecT out = LIBC_NAMESPACE::internal::convert_clock_timespec(
        c.input, c.from_time, c.to_time);
    EXPECT_EQ(out.tv_sec, c.expected.tv_sec);
    EXPECT_EQ(out.tv_nsec, c.expected.tv_nsec);
  }
}

} // namespace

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
  check_convert_clock_timespec_cases<timespec>();
  check_convert_clock_timespec_cases<Timespec32>();
  check_convert_clock_timespec_cases<Timespec64>();
}

TEST(LlvmLibcSupportLinuxTimeoutTest, ConvertClockFailure) {
  using namespace LIBC_NAMESPACE::time_units;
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
  auto converted = LIBC_NAMESPACE::internal::convert_clock(
      mono_now, CLOCK_MONOTONIC, CLOCK_REALTIME);
  ASSERT_TRUE(converted.has_value());
  EXPECT_GE(converted->tv_nsec, static_cast<decltype(converted->tv_nsec)>(0));
  EXPECT_LT(converted->tv_nsec,
            static_cast<decltype(converted->tv_nsec)>(1_s_ns));
}

TEST(LlvmLibcSupportLinuxTimeoutTest, TimespecGe) {
  using LIBC_NAMESPACE::internal::timespec_ge;

  static_assert(timespec_ge(timespec{10, 0}, timespec{10, 0}));
  static_assert(timespec_ge(timespec{10, 5}, timespec{10, 4}));
  static_assert(!timespec_ge(timespec{10, 4}, timespec{10, 5}));
  static_assert(timespec_ge(timespec{11, 0}, timespec{10, 999999999}));
  static_assert(!timespec_ge(timespec{10, 999999999}, timespec{11, 0}));
  static_assert(timespec_ge(timespec{-1, 5}, timespec{-2, 999999999}));
  static_assert(!timespec_ge(timespec{-2, 999999999}, timespec{-1, 0}));

  struct Case {
    timespec a;
    timespec b;
    bool expected;
  };
  const Case cases[] = {
      {timespec{0, 0}, timespec{0, 0}, true},
      {timespec{5, 100}, timespec{5, 100}, true},
      {timespec{5, 101}, timespec{5, 100}, true},
      {timespec{5, 99}, timespec{5, 100}, false},
      {timespec{6, 0}, timespec{5, 999999999}, true},
      {timespec{5, 999999999}, timespec{6, 0}, false},
      {timespec{-1, 0}, timespec{-2, 500}, true},
      {timespec{-2, 500}, timespec{-1, 0}, false},
  };
  for (const Case &c : cases)
    EXPECT_EQ(timespec_ge(c.a, c.b), c.expected);
}

TEST(LlvmLibcSupportLinuxTimeoutTest, CheckTimeoutStatus) {
  using LIBC_NAMESPACE::internal::check_timeout_status;
  using LIBC_NAMESPACE::internal::timeout_status_from_clock;
  using LIBC_NAMESPACE::internal::TimeoutCheck;

  static_assert(
      timeout_status_from_clock(false, timespec{0, 0}, timespec{0, 0}) ==
      TimeoutCheck::ClockFailed);
  static_assert(
      timeout_status_from_clock(true, timespec{10, 5}, timespec{10, 5}) ==
      TimeoutCheck::Expired);
  static_assert(
      timeout_status_from_clock(true, timespec{10, 6}, timespec{10, 5}) ==
      TimeoutCheck::Expired);
  static_assert(
      timeout_status_from_clock(true, timespec{10, 4}, timespec{10, 5}) ==
      TimeoutCheck::Pending);

  EXPECT_EQ(timeout_status_from_clock(false, timespec{0, 0}, timespec{0, 0}),
            TimeoutCheck::ClockFailed);
  EXPECT_EQ(timeout_status_from_clock(true, timespec{10, 5}, timespec{10, 5}),
            TimeoutCheck::Expired);
  EXPECT_EQ(timeout_status_from_clock(true, timespec{10, 4}, timespec{10, 5}),
            TimeoutCheck::Pending);

  auto mono_expired = AbsTimeout::from_timespec(timespec{0, 0}, false);
  ASSERT_TRUE(mono_expired.has_value());
  EXPECT_EQ(check_timeout_status(*mono_expired), TimeoutCheck::Expired);

  auto rt_expired = AbsTimeout::from_timespec(timespec{0, 0}, true);
  ASSERT_TRUE(rt_expired.has_value());
  EXPECT_EQ(check_timeout_status(*rt_expired), TimeoutCheck::Expired);

  timespec mono_now{};
  ASSERT_TRUE(
      LIBC_NAMESPACE::internal::clock_gettime(CLOCK_MONOTONIC, &mono_now)
          .has_value());
  mono_now.tv_sec += 60;
  auto mono_pending = AbsTimeout::from_timespec(mono_now, false);
  ASSERT_TRUE(mono_pending.has_value());
  EXPECT_EQ(check_timeout_status(*mono_pending), TimeoutCheck::Pending);

  timespec rt_now{};
  ASSERT_TRUE(LIBC_NAMESPACE::internal::clock_gettime(CLOCK_REALTIME, &rt_now)
                  .has_value());
  rt_now.tv_sec += 60;
  auto rt_pending = AbsTimeout::from_timespec(rt_now, true);
  ASSERT_TRUE(rt_pending.has_value());
  EXPECT_EQ(check_timeout_status(*rt_pending), TimeoutCheck::Pending);
}
