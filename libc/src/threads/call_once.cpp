//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Implementation of the C11 call_once function.
///
//===----------------------------------------------------------------------===//

#include "src/threads/call_once.h"
#include "hdr/types/once_flag.h"
#include "src/__support/common.h"
#include "src/__support/macros/config.h"
#include "src/__support/macros/null_check.h"
#include "src/__support/threads/callonce.h"
#include "src/__support/threads/callonce_cleanup.h"

namespace LIBC_NAMESPACE_DECL {

static_assert(sizeof(once_flag) == sizeof(CallOnceFlag) &&
                  alignof(once_flag) >= alignof(CallOnceFlag),
              "Mismatch between once_flag and internal CallOnceFlag.");

LLVM_LIBC_FUNCTION(void, call_once, (once_flag * flag, void (*func)(void))) {
  LIBC_CRASH_ON_NULLPTR(flag);
  LIBC_CRASH_ON_NULLPTR(func);
  callonce<callonce_impl::CleanupCallOnceGuard>(
      reinterpret_cast<CallOnceFlag *>(flag), func);
}

} // namespace LIBC_NAMESPACE_DECL
