//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Brzozowski derivative evaluation and regular expression matching interface.
///
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIBC_SRC___SUPPORT_REGEX_REGEX_MATCHER_H
#define LLVM_LIBC_SRC___SUPPORT_REGEX_REGEX_MATCHER_H

#include "hdr/types/size_t.h"
#include "src/__support/CPP/optional.h"
#include "src/__support/CPP/string_view.h"
#include "src/__support/error_or.h"
#include "src/__support/macros/attributes.h"
#include "src/__support/macros/config.h"
#include "src/__support/regex/regex_ast.h"
#include "src/__support/regex/regex_dfa_cache.h"
#include "src/__support/regex/regex_expr_pool.h"
#include "src/__support/regex/regex_internal.h"

namespace LIBC_NAMESPACE_DECL {
namespace regex {

/// Computes the Brzozowski derivative D_c(id) with respect to byte c when
/// stepping across c from a boundary position with active anchor mask
/// ctx_before.
///
/// Formally, D_c(L) = { w | c . w in L }.
ErrorOr<ExprId> derivative(ExprId id, uint8_t c, ExprPool &pool,
                           uint8_t ctx_before = ANCHOR_NONE);

/// Returns an expression that matches the reverse of every string that root
/// matches, with ANCHOR_BOL and ANCHOR_EOL swapped.  The new nodes are interned
/// in pool.  Returns REG_BADPAT if root is not a valid expression in pool, or
/// REG_ESPACE if pool or heap allocation fails; nodes interned before a failure
/// remain in pool and count against the pool's node limit
/// (ExprPool::max_nodes()).
ErrorOr<ExprId> reverse_expr(ExprId root, ExprPool &pool);

/// Outcome of the fast derivative matcher (run under RegexInternal::lock).
/// FallbackNFA indicates that runtime derivative states exceeded the
/// generational flush budget and the pool has been reset to Gen-0 so the
/// caller can release the lock and invoke the lock-free Antimirov NFA fallback.
enum class FastMatchStatus {
  Match,
  NoMatch,
  OutOfMemory,
  FallbackNFA,
};

/// Attempts to evaluate match() strictly read-only against a warm DFACache
/// (safe under RegexReadGuard shared across concurrent threads).  Returns
/// cpp::nullopt if the cache is uninitialised, anchors apply, or a cold
/// transition is encountered.
cpp::optional<MatchResult> try_match_warm(const RegexInternal &internal,
                                          cpp::string_view input,
                                          int eflags = 0);

/// Attempts to evaluate match_span() strictly read-only against a warm DFACache
/// (safe under RegexReadGuard).  Returns cpp::nullopt on any cache miss or
/// boundary requiring derivative evaluation under RegexWriteGuard.
cpp::optional<MatchResult> try_match_span_warm(const RegexInternal &internal,
                                               cpp::string_view input,
                                               MatchSpan &span, int eflags = 0);

/// Evaluates whether pattern matches any substring of input using lazy
/// Brzozowski derivatives with bounded generational Gen-1 flushing and optional
/// premultiplied DFACache acceleration.
FastMatchStatus match_fast(ExprPool &pool, const ExprId pattern,
                           cpp::string_view input, int cflags = 0,
                           int eflags = 0, DFACache *dfa_cache = nullptr);

/// Evaluates a compiled RegexInternal against input under caller lock.
FastMatchStatus match_fast(RegexInternal &internal, cpp::string_view input,
                           int eflags = 0);

/// Lock-free bounded-memory Antimirov / Bit-Vector NFA fallback operating
/// strictly on immutable Gen-0 AST nodes (safe without holding any lock).
MatchResult match_antimirov(const ExprPool &pool, const ExprId pattern,
                            cpp::string_view input, int cflags = 0,
                            int eflags = 0);

/// Lock-free Antimirov fallback for a compiled RegexInternal (lazily compiles
/// and caches internal.antimirov_fwd under internal.lock on first fallback,
/// then executes lock-free; caller must NOT hold internal.lock).
MatchResult match_antimirov(RegexInternal &internal, cpp::string_view input,
                            int eflags = 0);

/// Evaluates whether pattern matches any substring of input using lazy
/// Brzozowski derivatives, falling back to match_antimirov on frozen pools.
MatchResult match(ExprPool &pool, const ExprId pattern, cpp::string_view input,
                  int cflags = 0, int eflags = 0);

/// Evaluates a compiled RegexInternal against input under caller lock.
MatchResult match(RegexInternal &internal, cpp::string_view input,
                  int eflags = 0);

/// Finds the POSIX leftmost-longest whole-match byte span [start, end) using
/// lazy Brzozowski derivatives with bounded generational Gen-1 flushing and
/// optional premultiplied DFACache acceleration.
FastMatchStatus match_span_fast(ExprPool &pool, const ExprId pattern,
                                const ExprId reversed_pattern,
                                cpp::string_view input, MatchSpan &span,
                                int cflags = 0, int eflags = 0,
                                DFACache *dfa_cache = nullptr);

/// Fast span search for a compiled RegexInternal under caller lock.
FastMatchStatus match_span_fast(RegexInternal &internal, cpp::string_view input,
                                MatchSpan &span, int eflags = 0);

/// Lock-free bounded-memory Antimirov / Bit-Vector NFA span search operating
/// strictly on immutable Gen-0 AST nodes (safe without holding any lock).
MatchResult match_span_antimirov(const ExprPool &pool, const ExprId pattern,
                                 const ExprId reversed_pattern,
                                 cpp::string_view input, MatchSpan &span,
                                 int cflags = 0, int eflags = 0);

/// Lock-free Antimirov span search for a compiled RegexInternal (lazily
/// compiles and caches internal.antimirov_fwd/antimirov_rev under
/// internal.lock on first fallback, then executes lock-free; caller must NOT
/// hold internal.lock).
MatchResult match_span_antimirov(RegexInternal &internal,
                                 cpp::string_view input, MatchSpan &span,
                                 int eflags = 0);

/// Finds the POSIX leftmost-longest whole-match byte span [start, end) of
/// pattern in input.  reversed_pattern must be reverse_expr(pattern, pool).
/// On frozen pools, flushes Gen-1 runtime states and falls back to the
/// Antimirov NFA if state growth exceeds the flush budget.
/// Leaves span untouched unless MatchResult::Match is returned.
MatchResult match_span(ExprPool &pool, const ExprId pattern,
                       const ExprId reversed_pattern, cpp::string_view input,
                       MatchSpan &span, int cflags = 0, int eflags = 0);

/// Finds the POSIX leftmost-longest whole-match byte span for a compiled
/// RegexInternal under caller lock (must have been compiled without REG_NOSUB).
MatchResult match_span(RegexInternal &internal, cpp::string_view input,
                       MatchSpan &span, int eflags = 0);

} // namespace regex
} // namespace LIBC_NAMESPACE_DECL

#endif // LLVM_LIBC_SRC___SUPPORT_REGEX_REGEX_MATCHER_H
