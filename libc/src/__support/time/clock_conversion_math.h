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
#include "src/__support/CPP/limits.h"
#include "src/__support/CPP/type_traits.h"
#include "src/__support/macros/attributes.h"
#include "src/__support/macros/config.h"
#include "src/__support/time/units.h"
#include "src/__support/uint128.h"

namespace LIBC_NAMESPACE_DECL {
namespace internal {

// Pure overflow-safe clock domain conversion: computes
// (input - from_time) + to_time with exact signed 128-bit arithmetic and
// saturates to [min(tv_sec), max(tv_sec)] rather than invoking signed integer
// overflow UB. Templated on TimespecT so unit tests can exercise both 32-bit
// and 64-bit tv_sec layouts on any host.
// Precondition: input.tv_nsec, from_time.tv_nsec, and to_time.tv_nsec are
// normalised to [0, 1_s_ns).
template <typename TimespecT = timespec>
LIBC_INLINE constexpr TimespecT convert_clock_timespec(TimespecT input,
                                                       TimespecT from_time,
                                                       TimespecT to_time) {
  using SecT = decltype(input.tv_sec);
  using NsecT = decltype(input.tv_nsec);
  static_assert(cpp::is_signed_v<SecT> && sizeof(SecT) <= sizeof(int64_t),
                "convert_clock_timespec assumes signed tv_sec <= 64 bits");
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

  Int128 acc = Int128(input.tv_sec) - Int128(from_time.tv_sec) +
               Int128(to_time.tv_sec) + Int128(sec_carry);

  constexpr SecT SEC_MAX = cpp::numeric_limits<SecT>::max();
  constexpr SecT SEC_MIN = cpp::numeric_limits<SecT>::min();
  if (acc > Int128(SEC_MAX))
    return TimespecT{SEC_MAX, static_cast<NsecT>(1_s_ns - 1)};
  if (acc < Int128(SEC_MIN))
    return TimespecT{SEC_MIN, 0};

  return TimespecT{static_cast<SecT>(acc), static_cast<NsecT>(nsec)};
}

} // namespace internal
} // namespace LIBC_NAMESPACE_DECL

#endif // LLVM_LIBC_SRC___SUPPORT_TIME_CLOCK_CONVERSION_MATH_H
