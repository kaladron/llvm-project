//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Process-wide single-threaded state tracking.
///
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIBC_SRC___SUPPORT_THREADS_SINGLE_THREADED_H
#define LLVM_LIBC_SRC___SUPPORT_THREADS_SINGLE_THREADED_H

#include "src/__support/macros/attributes.h"
#include "src/__support/macros/config.h"

#ifdef LIBC_FULL_BUILD
#include "hdr/stdint_proxy.h"
#include "src/__support/CPP/atomic.h"
#include "src/__support/macros/optimization.h"
#endif // LIBC_FULL_BUILD

namespace LIBC_NAMESPACE_DECL {

#ifdef LIBC_FULL_BUILD

namespace internal {

// Conservative cache-line alignment so this read-mostly flag does not
// false-share with mutable globals; wrapping it in a struct rounds the
// allocation size up to a full line.
LIBC_INLINE_VAR constexpr unsigned SINGLE_THREADED_CACHE_LINE_SIZE = 64;

struct alignas(SINGLE_THREADED_CACHE_LINE_SIZE) SingleThreadedState {
  // 0 = multithreaded, or before do_start() (e.g. non-hermetic unit tests);
  // 1 = single-threaded under LLVM-libc startup (set by do_start(), cleared
  //     before the first thread creation or CLONE_VM clone syscall).
  //     Monotonic 1 -> 0 across the process lifetime.
  cpp::Atomic<uint8_t> single_threaded{0};
};

LIBC_INLINE_VAR LIBC_CONSTINIT SingleThreadedState single_threaded_state{};

} // namespace internal

// Returns true iff the process is known to be single-threaded under full-build
// LLVM-libc startup. Remains false when do_start() has not run; callers must
// still never elide atomics for PROCESS_SHARED locks.
LIBC_INLINE bool is_single_threaded() {
  return internal::single_threaded_state.single_threaded.load(
             cpp::MemoryOrder::RELAXED) != 0;
}

// Called once during process startup in do_start() after TLS/TCB setup.
LIBC_INLINE void mark_process_single_threaded() {
  internal::single_threaded_state.single_threaded.store(
      1, cpp::MemoryOrder::RELAXED);
}

// Called before spawning any thread or shared-VM clone. Program order covers
// the parent, and the clone() syscall orders this store before any instruction
// in the child, so no acquire pairing is needed. The initial relaxed load
// avoids dirtying the cache line on subsequent thread creations.
LIBC_INLINE void mark_process_multithreaded() {
  if (LIBC_UNLIKELY(internal::single_threaded_state.single_threaded.load(
                        cpp::MemoryOrder::RELAXED) != 0))
    internal::single_threaded_state.single_threaded.store(
        0, cpp::MemoryOrder::RELAXED);
}

#else // !LIBC_FULL_BUILD

// In overlay builds, do_start() never runs, so the process cannot be assumed
// single-threaded. Returning a constant false lets callers fold the fast path
// away with zero runtime overhead.
LIBC_INLINE constexpr bool is_single_threaded() { return false; }
LIBC_INLINE void mark_process_single_threaded() {}
LIBC_INLINE void mark_process_multithreaded() {}

#endif // LIBC_FULL_BUILD

} // namespace LIBC_NAMESPACE_DECL

#endif // LLVM_LIBC_SRC___SUPPORT_THREADS_SINGLE_THREADED_H
