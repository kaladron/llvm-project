//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Pure overflow-safe clock conversion arithmetic.
///
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIBC_SRC___SUPPORT_TIME_CLOCK_CONVERSION_MATH_H
#define LLVM_LIBC_SRC___SUPPORT_TIME_CLOCK_CONVERSION_MATH_H

#include "hdr/stdint_proxy.h"
#include "hdr/types/struct_timespec.h"
#include "hdr/types/time_t.h" // IWYU pragma: keep
#include "src/__support/CPP/limits.h"
#include "src/__support/CPP/type_traits.h"
#include "src/__support/macros/attributes.h"
#include "src/__support/macros/config.h"
#include "src/__support/time/units.h"

namespace LIBC_NAMESPACE_DECL {
namespace internal {

namespace clock_conversion_detail {

// Exact two-word signed 128-bit accumulator (hi * 2^64 + lo) avoids __int128
// libcalls on 32-bit targets and signed overflow UB on all platforms.
struct Signed128Acc {
  int64_t hi = 0;
  uint64_t lo = 0;

  LIBC_INLINE constexpr void add(int64_t v) {
    uint64_t uv = static_cast<uint64_t>(v);
    uint64_t next_lo = lo + uv;
    int64_t carry = next_lo < lo ? 1 : 0;
    hi += (v < 0 ? -1 : 0) + carry;
    lo = next_lo;
  }

  LIBC_INLINE constexpr void sub(int64_t v) {
    uint64_t uv = static_cast<uint64_t>(v);
    int64_t borrow = lo < uv ? 1 : 0;
    lo -= uv;
    hi -= (v < 0 ? -1 : 0) + borrow;
  }
};

} // namespace clock_conversion_detail

// Pure overflow-safe clock domain conversion: computes
// (input - from_time) + to_time with exact signed arithmetic and saturates to
// [min(time_t), max(time_t)] rather than invoking signed integer overflow UB.
// Precondition: input.tv_nsec, from_time.tv_nsec, and to_time.tv_nsec are
// normalized to [0, 1_s_ns).
LIBC_INLINE constexpr timespec
convert_clock_timespec(timespec input, timespec from_time, timespec to_time) {
  static_assert(cpp::is_signed_v<time_t> && sizeof(time_t) <= sizeof(int64_t),
                "convert_clock_timespec assumes signed time_t <= 64 bits");
  using namespace time_units;
  int64_t nsec = static_cast<int64_t>(input.tv_nsec) -
                 static_cast<int64_t>(from_time.tv_nsec) +
                 static_cast<int64_t>(to_time.tv_nsec);
  int64_t sec_carry = 0;
  if (nsec >= 1_s_ns) {
    nsec -= 1_s_ns;
    sec_carry = 1;
  } else if (nsec < 0) {
    nsec += 1_s_ns;
    sec_carry = -1;
  }

  clock_conversion_detail::Signed128Acc acc{};
  acc.add(static_cast<int64_t>(input.tv_sec));
  acc.sub(static_cast<int64_t>(from_time.tv_sec));
  acc.add(static_cast<int64_t>(to_time.tv_sec));
  acc.add(sec_carry);

  constexpr time_t TIME_MAX = cpp::numeric_limits<time_t>::max();
  constexpr time_t TIME_MIN = cpp::numeric_limits<time_t>::min();
  if (acc.hi > 0 || (acc.hi == 0 && acc.lo > static_cast<uint64_t>(TIME_MAX)))
    return timespec{TIME_MAX, static_cast<decltype(input.tv_nsec)>(1_s_ns - 1)};
  if (acc.hi < -1 ||
      (acc.hi == -1 &&
       acc.lo < static_cast<uint64_t>(static_cast<int64_t>(TIME_MIN))))
    return timespec{TIME_MIN, 0};

  timespec output{};
  output.tv_sec = static_cast<time_t>(static_cast<int64_t>(acc.lo));
  output.tv_nsec = static_cast<decltype(output.tv_nsec)>(nsec);
  return output;
}

} // namespace internal
} // namespace LIBC_NAMESPACE_DECL

#endif // LLVM_LIBC_SRC___SUPPORT_TIME_CLOCK_CONVERSION_MATH_H
