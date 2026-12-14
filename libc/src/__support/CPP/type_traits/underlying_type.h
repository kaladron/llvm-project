//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Implementation of the underlying_type type trait.
///
//===----------------------------------------------------------------------===//
#ifndef LLVM_LIBC_SRC___SUPPORT_CPP_TYPE_TRAITS_UNDERLYING_TYPE_H
#define LLVM_LIBC_SRC___SUPPORT_CPP_TYPE_TRAITS_UNDERLYING_TYPE_H

#include "src/__support/CPP/type_traits/is_enum.h"
#include "src/__support/macros/config.h"

namespace LIBC_NAMESPACE_DECL {
namespace cpp {

namespace detail {
// __underlying_type is a hard error on non-enums in both Clang and GCC; guard
// with is_enum_v so underlying_type is SFINAE-friendly (C++20 P0340R3) while
// keeping underlying_type<T> a single-parameter template.
template <typename T, bool> struct underlying_type_impl {};
template <typename T> struct underlying_type_impl<T, true> {
  using type = __underlying_type(T);
};
} // namespace detail

// underlying_type
template <typename T>
struct underlying_type : detail::underlying_type_impl<T, is_enum_v<T>> {};

template <typename T>
using underlying_type_t = typename underlying_type<T>::type;

} // namespace cpp
} // namespace LIBC_NAMESPACE_DECL

#endif // LLVM_LIBC_SRC___SUPPORT_CPP_TYPE_TRAITS_UNDERLYING_TYPE_H
