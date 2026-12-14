//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Shared outcome enum for futex wait operations across OS backends.
///
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIBC_SRC___SUPPORT_THREADS_FUTEX_WAIT_OUTCOME_H
#define LLVM_LIBC_SRC___SUPPORT_THREADS_FUTEX_WAIT_OUTCOME_H

#include "src/__support/macros/config.h"

namespace LIBC_NAMESPACE_DECL {

enum class FutexWaitOutcome { Woken, ValueChanged };

} // namespace LIBC_NAMESPACE_DECL

#endif // LLVM_LIBC_SRC___SUPPORT_THREADS_FUTEX_WAIT_OUTCOME_H
