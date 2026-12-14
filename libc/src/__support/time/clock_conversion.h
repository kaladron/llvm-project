//===--- clock conversion implementation ------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIBC_SRC___SUPPORT_TIME_CLOCK_CONVERSION_H
#define LLVM_LIBC_SRC___SUPPORT_TIME_CLOCK_CONVERSION_H

#include "hdr/types/clockid_t.h"
#include "hdr/types/struct_timespec.h"
#include "src/__support/CPP/optional.h"
#include "src/__support/macros/attributes.h"
#include "src/__support/macros/config.h"
#include "src/__support/time/clock_conversion_math.h"
#include "src/__support/time/clock_gettime.h"

namespace LIBC_NAMESPACE_DECL {
namespace internal {

// @brief Convert a timespec value from one clock domain to another.
//
// The function takes a timestamp that is expressed in terms of the clock
// identified by param from and returns an equivalent timestamp expressed
// in terms of the clock identified by param to.
//
// Internally it obtains the current time of both clocks with
// clock_gettime, then subtracts the source clock's value and
// adds the target clock's value. The result is normalised so that
// the nanoseconds field is always in the range [0, 1 s), saturating to
// [min(tv_sec), max(tv_sec)] on overflow.
//
// This is useful, for example, for converting a value obtained from
// CLOCK_MONOTONIC to CLOCK_REALTIME (or vice-versa) so that the
// timestamp can be displayed to a user or stored in a format that
// is independent of the original clock domain.
//
// @param input The timestamp to convert
// @param from Clock ID of the original timestamp (e.g. CLOCK_MONOTONIC).
// @param to Clock ID of the desired timestamp (e.g. CLOCK_REALTIME).
// @return The converted timespec, or cpp::nullopt if reading either clock
// fails.
//
LIBC_INLINE cpp::optional<timespec>
convert_clock(timespec input, clockid_t from, clockid_t to) {
  timespec from_time{};
  timespec to_time{};
  if (!internal::clock_gettime(from, &from_time).has_value() ||
      !internal::clock_gettime(to, &to_time).has_value())
    return cpp::nullopt;
  return convert_clock_timespec(input, from_time, to_time);
}

} // namespace internal
} // namespace LIBC_NAMESPACE_DECL

#endif // LLVM_LIBC_SRC___SUPPORT_TIME_CLOCK_CONVERSION_H
