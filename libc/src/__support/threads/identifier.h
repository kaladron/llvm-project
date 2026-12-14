//===--- Thread Identifier Header --------------------------------*- C++-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIBC_SRC___SUPPORT_THREADS_IDENTIFIER_H
#define LLVM_LIBC_SRC___SUPPORT_THREADS_IDENTIFIER_H

#include "hdr/types/pid_t.h"
#include "src/__support/CPP/atomic.h"
#include "src/__support/macros/attributes.h"
#include "src/__support/macros/config.h"
#include "src/__support/macros/optimization.h"
#include "src/__support/macros/properties/os.h"

#if defined(LIBC_FULL_BUILD) && defined(LIBC_TARGET_OS_IS_LINUX)
#include "src/__support/threads/tcb.h"
#include "src/__support/threads/thread_attributes.h"
#endif

#if defined(LIBC_TARGET_OS_IS_LINUX)
#include "src/__support/OSUtil/linux/syscall_wrappers/gettid.h"
#else
#include "src/__support/OSUtil/syscall.h"
#include <sys/syscall.h>
#endif

namespace LIBC_NAMESPACE_DECL {
namespace internal {

LIBC_INLINE pid_t *get_tid_cache() {
#if defined(LIBC_FULL_BUILD) && defined(LIBC_TARGET_OS_IS_LINUX)
  if (LIBC_UNLIKELY(!has_libc_tcb()))
    return nullptr;
  return &get_current_thread_attrib()->tid;
#else
  // In non-full build mode, we do not control the fork routine. Therefore,
  // we do not cache tid at all.
  return nullptr;
#endif
}

#if defined(LIBC_FULL_BUILD) && defined(LIBC_TARGET_OS_IS_LINUX)
LIBC_COLD LIBC_NOINLINE LIBC_INLINE pid_t gettid_syscall_slow() {
  return linux_syscalls::gettid();
}
#endif

LIBC_INLINE pid_t gettid() {
#if defined(LIBC_FULL_BUILD) && defined(LIBC_TARGET_OS_IS_LINUX)
  pid_t *cache = get_tid_cache();
  if (LIBC_LIKELY(cache != nullptr)) {
    pid_t cached =
        cpp::AtomicRef<pid_t>(*cache).load(cpp::MemoryOrder::RELAXED);
    if (LIBC_LIKELY(cached > 0))
      return cached;
  }
  return gettid_syscall_slow();
#elif defined(LIBC_TARGET_OS_IS_LINUX)
  return linux_syscalls::gettid();
#else
  return syscall_impl<pid_t>(SYS_gettid);
#endif
}

LIBC_INLINE void force_set_tid(pid_t tid) {
  pid_t *cache = get_tid_cache();
  if (cache)
    cpp::AtomicRef<pid_t>(*cache).store(tid, cpp::MemoryOrder::RELAXED);
}

} // namespace internal
} // namespace LIBC_NAMESPACE_DECL

#endif // LLVM_LIBC_SRC___SUPPORT_THREADS_IDENTIFIER_H
