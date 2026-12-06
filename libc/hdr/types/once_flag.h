//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Proxy header for once_flag.
///
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIBC_HDR_TYPES_ONCE_FLAG_H
#define LLVM_LIBC_HDR_TYPES_ONCE_FLAG_H

#ifdef LIBC_FULL_BUILD

#include "include/llvm-libc-types/once_flag.h"

#else // Overlay mode

#error "once_flag is not available in overlay mode"

#endif // LIBC_FULL_BUILD

#endif // LLVM_LIBC_HDR_TYPES_ONCE_FLAG_H
