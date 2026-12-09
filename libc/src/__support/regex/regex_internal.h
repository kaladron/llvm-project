//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Internal compiled regular expression representation owned by regex_t.
///
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIBC_SRC___SUPPORT_REGEX_REGEX_INTERNAL_H
#define LLVM_LIBC_SRC___SUPPORT_REGEX_REGEX_INTERNAL_H

#include "src/__support/CPP/unique_ptr.h"
#include "src/__support/macros/attributes.h"
#include "src/__support/macros/config.h"
#include "src/__support/regex/regex_ast.h"
#include "src/__support/regex/regex_dfa_cache.h"
#include "src/__support/regex/regex_expr_pool.h"
#include "src/__support/regex/regex_submatch.h"

#if defined(LIBC_THREAD_MODE) && LIBC_THREAD_MODE == LIBC_THREAD_MODE_SINGLE
#define LIBC_REGEX_LOCK_MODE_NOOP 1
#elif (defined(__linux__) || defined(__APPLE__)) &&                            \
    (!defined(LIBC_THREAD_MODE) ||                                             \
     LIBC_THREAD_MODE == LIBC_THREAD_MODE_PLATFORM)
#define LIBC_REGEX_LOCK_MODE_RAW_RWLOCK 1
#include "src/__support/threads/raw_rwlock.h"
#include "src/__support/threads/sleep.h"
#else
#include "src/__support/threads/spin_lock.h"
#endif

namespace LIBC_NAMESPACE_DECL {
namespace regex {

/// Platform-dispatched reader/writer lock for RegexInternal.
/// Uses NoopLock under LIBC_THREAD_MODE_SINGLE (zero instructions on
/// GPU/baremetal), RawRwLock on futex platforms (OS-parked waiters and shared
/// multi-core reads on warm DFACache hits), and SpinLock elsewhere.
class RegexLock {
#if defined(LIBC_REGEX_LOCK_MODE_NOOP)
public:
  LIBC_INLINE constexpr RegexLock() = default;
  LIBC_INLINE void read_lock() {}
  LIBC_INLINE void write_lock() {}
  LIBC_INLINE void unlock() {}
#elif defined(LIBC_REGEX_LOCK_MODE_RAW_RWLOCK)
  RawRwLock rw{};

public:
  LIBC_INLINE constexpr RegexLock() = default;
  LIBC_INLINE void read_lock() {
    while (rw.read_lock() != RawRwLock::LockResult::Success)
      sleep_briefly();
  }
  LIBC_INLINE void write_lock() { (void)rw.write_lock(); }
  LIBC_INLINE void unlock() { (void)rw.unlock(); }
#else
  SpinLock spin{};

public:
  LIBC_INLINE constexpr RegexLock() = default;
  LIBC_INLINE void read_lock() { spin.lock(); }
  LIBC_INLINE void write_lock() { spin.lock(); }
  LIBC_INLINE void unlock() { spin.unlock(); }
#endif
};

#undef LIBC_REGEX_LOCK_MODE_NOOP
#undef LIBC_REGEX_LOCK_MODE_RAW_RWLOCK

/// Scoped shared read lock guard for warm DFACache lookups.
class RegexReadGuard {
  RegexLock &lock;

public:
  LIBC_INLINE explicit RegexReadGuard(RegexLock &l) : lock(l) {
    lock.read_lock();
  }
  LIBC_INLINE ~RegexReadGuard() { lock.unlock(); }
  RegexReadGuard(const RegexReadGuard &) = delete;
  RegexReadGuard &operator=(const RegexReadGuard &) = delete;
};

/// Scoped exclusive write lock guard for cold transitions and Gen-1 flushes.
class RegexWriteGuard {
  RegexLock &lock;

public:
  LIBC_INLINE explicit RegexWriteGuard(RegexLock &l) : lock(l) {
    lock.write_lock();
  }
  LIBC_INLINE ~RegexWriteGuard() { lock.unlock(); }
  RegexWriteGuard(const RegexWriteGuard &) = delete;
  RegexWriteGuard &operator=(const RegexWriteGuard &) = delete;
};

/// Internal state stored in regex_t::__internal after a successful regcomp.
struct RegexInternal {
  /// Arena and hash-consing table for the pattern AST and derivative states.
  ExprPool pool;
  /// Root ExprId of the compiled regular expression.
  ExprId root = INVALID_EXPR_ID;
  /// Reversed AST used to find leftmost match starts (INVALID_EXPR_ID when
  /// compiled with REG_NOSUB).
  ExprId reversed_root = INVALID_EXPR_ID;
  /// Compilation flags passed to regcomp.
  int cflags = 0;
  /// True iff every string matched by root must begin with prefix_byte.
  bool has_prefix_byte = false;
  /// Required first byte for SIMD find_first_character skip-ahead.
  uint8_t prefix_byte = 0;
  /// Reader/writer lock coordinating warm DFACache reads with cold derivative
  /// interning and generational flushes across concurrent regexec calls.
  RegexLock lock{};
  /// Immutable parse tree for span-restricted subgroup capture and
  /// backreference matching (null when REG_NOSUB is set with no live
  /// backreferences, or when re_nsub == 0).
  cpp::unique_ptr<SubmatchTree> submatch;
  /// Lazily allocated byte-class compressed DFA transition cache (allocated on
  /// first regexec so regcomp heap footprint stays compact).
  cpp::unique_ptr<DFACache> dfa_cache;
};

/// Extracts a required leading single-byte literal from an immutable Gen-0 AST
/// by walking left Concat spines.  Rejects case-folded pairs (lo != hi) and
/// nullable/anchored prefixes.
LIBC_INLINE bool extract_prefix_byte(const ExprPool &pool, ExprId root,
                                     uint8_t &out_byte) {
  ExprId cur = root;
  while (true) {
    const Expr e = pool.get_base(cur);
    if (e.kind == ExprKind::Concat) {
      cur = e.bin.left;
      continue;
    }
    if (e.kind == ExprKind::Literal && e.lit.lo == e.lit.hi) {
      out_byte = e.lit.lo;
      return true;
    }
    return false;
  }
}

} // namespace regex
} // namespace LIBC_NAMESPACE_DECL

#endif // LLVM_LIBC_SRC___SUPPORT_REGEX_REGEX_INTERNAL_H
