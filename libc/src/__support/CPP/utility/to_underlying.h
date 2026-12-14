//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Implementation of the to_underlying utility.
///
//===----------------------------------------------------------------------===//
#ifndef LLVM_LIBC_SRC___SUPPORT_CPP_UTILITY_TO_UNDERLYING_H
#define LLVM_LIBC_SRC___SUPPORT_CPP_UTILITY_TO_UNDERLYING_H

#include "src/__support/CPP/type_traits/underlying_type.h"
#include "src/__support/macros/attributes.h"
#include "src/__support/macros/config.h"

namespace LIBC_NAMESPACE_DECL {
namespace cpp {

// to_underlying (C++23)
template <typename Enum>
[[nodiscard]] LIBC_INLINE constexpr cpp::underlying_type_t<Enum>
to_underlying(Enum value) noexcept {
  return static_cast<cpp::underlying_type_t<Enum>>(value);
}

} // namespace cpp
} // namespace LIBC_NAMESPACE_DECL

#endif // LLVM_LIBC_SRC___SUPPORT_CPP_UTILITY_TO_UNDERLYING_H
