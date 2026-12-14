//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Implementation of pthread_mutexattr_getprotocol.
///
//===----------------------------------------------------------------------===//

#include "src/pthread/pthread_mutexattr_getprotocol.h"
#include "src/__support/common.h"
#include "src/__support/macros/config.h"
#include "src/__support/macros/null_check.h"
#include "src/pthread/pthread_mutexattr.h"

namespace LIBC_NAMESPACE_DECL {

LLVM_LIBC_FUNCTION(int, pthread_mutexattr_getprotocol,
                   (const pthread_mutexattr_t *__restrict attr,
                    int *__restrict protocol)) {
  LIBC_CRASH_ON_NULLPTR(attr);
  LIBC_CRASH_ON_NULLPTR(protocol);

  *protocol = get_mutexattr_protocol(*attr);
  return 0;
}

} // namespace LIBC_NAMESPACE_DECL
