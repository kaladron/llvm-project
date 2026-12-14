//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Dispatches to the OS Thread Control Block and tracks whether LLVM-libc's
/// TCB is active.
///
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIBC_SRC___SUPPORT_THREADS_TCB_H
#define LLVM_LIBC_SRC___SUPPORT_THREADS_TCB_H

#include "src/__support/CPP/atomic.h"
#include "src/__support/macros/attributes.h"
#include "src/__support/macros/config.h"
#include "src/__support/macros/properties/os.h"

#if defined(LIBC_TARGET_OS_IS_LINUX)
#include "src/__support/threads/linux/tcb.h"
#else
#error "Unsupported OS for Thread Control Block"
#endif

namespace LIBC_NAMESPACE_DECL {
namespace internal {

// Set to true by startup code once LLVM-libc's own ThreadControlBlock has been
// installed as the active thread pointer. Remains false before do_start() runs
// (e.g. non-hermetic unit tests where the host C library owns the thread
// pointer register).
LIBC_INLINE_VAR LIBC_CONSTINIT cpp::Atomic<bool> libc_tcb_initialized{false};

} // namespace internal

// Returns true iff LLVM-libc's own ThreadControlBlock is active in the thread
// pointer register.
LIBC_INLINE bool has_libc_tcb() {
  return internal::libc_tcb_initialized.load(cpp::MemoryOrder::RELAXED);
}

// Called once during process startup after the main thread's TCB is installed.
LIBC_INLINE void mark_libc_tcb_initialized() {
  internal::libc_tcb_initialized.store(true, cpp::MemoryOrder::RELAXED);
}

} // namespace LIBC_NAMESPACE_DECL

#endif // LLVM_LIBC_SRC___SUPPORT_THREADS_TCB_H
