//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Implementation of the pthread_once function.
///
//===----------------------------------------------------------------------===//

#include "src/pthread/pthread_once.h"
#include "hdr/types/pthread_once_t.h"
#include "src/__support/common.h"
#include "src/__support/macros/config.h"
#include "src/__support/macros/null_check.h"
#include "src/__support/threads/callonce.h"
#include "src/__support/threads/callonce_cleanup.h"

namespace LIBC_NAMESPACE_DECL {

static_assert(sizeof(pthread_once_t) == sizeof(CallOnceFlag) &&
                  alignof(pthread_once_t) >= alignof(CallOnceFlag),
              "Mismatch between pthread_once_t and internal CallOnceFlag.");

LLVM_LIBC_FUNCTION(int, pthread_once,
                   (pthread_once_t * flag, void (*func)(void))) {
  LIBC_CRASH_ON_NULLPTR(flag);
  LIBC_CRASH_ON_NULLPTR(func);
  return callonce<callonce_impl::CleanupCallOnceGuard>(
      reinterpret_cast<CallOnceFlag *>(flag), func);
}

} // namespace LIBC_NAMESPACE_DECL
