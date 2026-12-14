//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Process-wide single-threaded and TCB initialization tracking.
///
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIBC_SRC___SUPPORT_THREADS_SINGLE_THREADED_H
#define LLVM_LIBC_SRC___SUPPORT_THREADS_SINGLE_THREADED_H

#include "hdr/stdint_proxy.h"
#include "src/__support/CPP/atomic.h"
#include "src/__support/macros/attributes.h"
#include "src/__support/macros/config.h"
#include "src/__support/macros/optimization.h"

namespace LIBC_NAMESPACE_DECL {

// Read-mostly process-level state shared across threading primitives.
// Isolated on its own cache line so single-threaded checks never false-share
// with mutable globals.
struct alignas(64) ProcessThreadState {
  // 0 = multithreaded (or host unit test / overlay build);
  // 1 = single-threaded under LLVM-libc startup (set by do_start(), cleared to
  //     0 with RELEASE before the first thread creation syscall). Monotonic
  //     1 -> 0 across the process lifetime.
  cpp::Atomic<uint8_t> single_threaded{0};

  // Set to 1 by do_start() once LLVM-libc's ThreadControlBlock has been
  // installed as the active thread pointer.
  uint8_t tcb_initialized{0};
};

static_assert(sizeof(ProcessThreadState) == 64 &&
                  alignof(ProcessThreadState) == 64,
              "ProcessThreadState must fit on one 64-byte cache line.");

LIBC_INLINE_VAR LIBC_CONSTINIT ProcessThreadState process_thread_state{};

// Returns true iff the process is known to be single-threaded under full-build
// LLVM-libc ownership. Remains false when do_start() has not run (e.g. host
// unit tests or overlay builds); callers must still never elide atomics for
// PROCESS_SHARED locks.
LIBC_INLINE bool is_single_threaded() {
  return process_thread_state.single_threaded.load(cpp::MemoryOrder::RELAXED) !=
         0;
}

// Called once during process startup in do_start() after TLS/TCB setup.
LIBC_INLINE void mark_process_single_threaded() {
  process_thread_state.tcb_initialized = 1;
  process_thread_state.single_threaded.store(1, cpp::MemoryOrder::RELAXED);
}

// Called before spawning any thread or shared-VM clone. The RELEASE store
// synchronizes-with clone() so neither parent nor child observes
// single-threaded mode after the first thread spawn begins.
LIBC_INLINE void mark_process_multithreaded() {
  if (LIBC_UNLIKELY(process_thread_state.single_threaded.load(
                        cpp::MemoryOrder::RELAXED) != 0))
    process_thread_state.single_threaded.store(0, cpp::MemoryOrder::RELEASE);
}

// Returns true iff LLVM-libc's own ThreadControlBlock is active in the thread
// pointer register.
LIBC_INLINE bool has_libc_tcb() {
  return process_thread_state.tcb_initialized != 0;
}

} // namespace LIBC_NAMESPACE_DECL

#endif // LLVM_LIBC_SRC___SUPPORT_THREADS_SINGLE_THREADED_H
