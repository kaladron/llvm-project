//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Implementation of pthread_mutexattr_setprotocol.
///
//===----------------------------------------------------------------------===//

#include "src/pthread/pthread_mutexattr_setprotocol.h"
#include "hdr/errno_macros.h"
#include "hdr/pthread_macros.h"
#include "src/__support/common.h"
#include "src/__support/macros/config.h"
#include "src/__support/macros/null_check.h"
#include "src/pthread/pthread_mutexattr.h"

namespace LIBC_NAMESPACE_DECL {

LLVM_LIBC_FUNCTION(int, pthread_mutexattr_setprotocol,
                   (pthread_mutexattr_t * attr, int protocol)) {
  LIBC_CRASH_ON_NULLPTR(attr);

  switch (protocol) {
  case PTHREAD_PRIO_NONE:
  case PTHREAD_PRIO_INHERIT: {
    pthread_mutexattr_t old = *attr;
    old &= ~static_cast<unsigned int>(PThreadMutexAttrPos::PROTOCOL_MASK);
    *attr = old |
            (static_cast<unsigned int>(protocol)
             << static_cast<unsigned int>(PThreadMutexAttrPos::PROTOCOL_SHIFT));
    return 0;
  }
  case PTHREAD_PRIO_PROTECT:
    return ENOTSUP;
  default:
    return EINVAL;
  }
}

} // namespace LIBC_NAMESPACE_DECL
