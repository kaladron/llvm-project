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

#include "hdr/stdint_proxy.h"
#include "src/__support/CPP/unique_ptr.h"
#include "src/__support/macros/attributes.h"
#include "src/__support/macros/config.h"
#include "src/__support/regex/regex_ast.h"
#include "src/__support/regex/regex_dfa_cache.h"
#include "src/__support/regex/regex_expr_pool.h"
#include "src/__support/regex/regex_submatch.h"

#if defined(LIBC_THREAD_MODE) && LIBC_THREAD_MODE == LIBC_THREAD_MODE_SINGLE
#define LIBC_REGEX_LOCK_MODE_NOOP 1
#elif (!defined(LIBC_THREAD_MODE) ||                                           \
       LIBC_THREAD_MODE == LIBC_THREAD_MODE_PLATFORM) &&                       \
    (defined(LIBC_REGEX_USE_RAW_RWLOCK) ? LIBC_REGEX_USE_RAW_RWLOCK            \
                                        : defined(__linux__))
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

/// Node kind inside a lazily compiled Antimirov / Bit-Vector fallback NFA.
enum class NfaKind : uint8_t {
  Dead,
  Accept,
  Literal,
  ByteSet,
  Anchor,
  Split,
  BitVecRepeat,
};

/// Compact 16-byte state for the lock-free Antimirov / Bit-Vector fallback NFA.
struct NfaState {
  NfaKind kind = NfaKind::Dead;
  uint8_t data8_a = 0; // Literal.lo or Anchor.mask
  uint8_t data8_b = 0; // Literal.hi
  uint8_t bv_min = 0;
  uint16_t bv_max = 0;
  uint16_t bv_idx = 0;
  uint32_t out1 = 0;
  uint32_t out2 = 0; // Split.out2, ByteSet id, or UINT32_MAX for Literal BV

  static constexpr NfaState make_accept() {
    NfaState s;
    s.kind = NfaKind::Accept;
    return s;
  }
  static constexpr NfaState make_literal(uint8_t lo, uint8_t hi, uint32_t out) {
    NfaState s;
    s.kind = NfaKind::Literal;
    s.data8_a = lo;
    s.data8_b = hi;
    s.out1 = out;
    return s;
  }
  static constexpr NfaState make_byte_set(uint32_t bs_id, uint32_t out) {
    NfaState s;
    s.kind = NfaKind::ByteSet;
    s.out1 = out;
    s.out2 = bs_id;
    return s;
  }
  static constexpr NfaState make_anchor(uint8_t mask, uint32_t out) {
    NfaState s;
    s.kind = NfaKind::Anchor;
    s.data8_a = mask;
    s.out1 = out;
    return s;
  }
  static constexpr NfaState make_split(uint32_t o1, uint32_t o2) {
    NfaState s;
    s.kind = NfaKind::Split;
    s.out1 = o1;
    s.out2 = o2;
    return s;
  }
  static constexpr NfaState make_bv_lit(uint8_t lo, uint8_t hi, uint8_t min_r,
                                        uint16_t max_r, uint16_t idx,
                                        uint32_t out) {
    NfaState s;
    s.kind = NfaKind::BitVecRepeat;
    s.data8_a = lo;
    s.data8_b = hi;
    s.bv_min = min_r;
    s.bv_max = max_r;
    s.bv_idx = idx;
    s.out1 = out;
    s.out2 = UINT32_MAX;
    return s;
  }
  static constexpr NfaState make_bv_set(uint32_t bs_id, uint8_t min_r,
                                        uint16_t max_r, uint16_t idx,
                                        uint32_t out) {
    NfaState s;
    s.kind = NfaKind::BitVecRepeat;
    s.bv_min = min_r;
    s.bv_max = max_r;
    s.bv_idx = idx;
    s.out1 = out;
    s.out2 = bs_id;
    return s;
  }
};
static_assert(sizeof(NfaState) == 16);

/// Compiled Thompson + Bit-Vector fallback NFA built lazily from immutable
/// Gen-0 AST nodes and cached on RegexInternal for lock-free reuse across
/// subsequent fallback regexec calls.
struct AntimirovNFA {
  cpp::unique_ptr<NfaState[]> states;
  uint32_t num_states = 0;
  uint32_t cap = 0;
  uint32_t start = 0;
  uint32_t accept = 0;
  uint16_t num_bvs = 0;

  AntimirovNFA() = default;
  AntimirovNFA(AntimirovNFA &&) = delete;
  AntimirovNFA &operator=(AntimirovNFA &&) = delete;

  bool alloc_state(uint32_t &out_id);
  bool compile(const ExprPool &pool, ExprId root);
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
  /// Lazily compiled immutable forward and reverse Antimirov fallback NFAs
  /// (null until a pattern first triggers FallbackNFA; reused lock-free once
  /// built).
  cpp::unique_ptr<AntimirovNFA> antimirov_fwd;
  cpp::unique_ptr<AntimirovNFA> antimirov_rev;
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
