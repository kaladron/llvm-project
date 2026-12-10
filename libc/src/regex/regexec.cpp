//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Implementation of regexec.
///
//===----------------------------------------------------------------------===//

#include "src/regex/regexec.h"

#include "hdr/regex_macros.h"
#include "hdr/types/regoff_t.h"
#include "src/__support/CPP/limits.h"
#include "src/__support/CPP/optional.h"
#include "src/__support/CPP/span.h"
#include "src/__support/CPP/string_view.h"
#include "src/__support/common.h"
#include "src/__support/libc_assert.h"
#include "src/__support/macros/config.h"
#include "src/__support/macros/null_check.h"
#include "src/__support/regex/regex_ast.h"
#include "src/__support/regex/regex_backtrack.h"
#include "src/__support/regex/regex_internal.h"
#include "src/__support/regex/regex_matcher.h"
#include "src/__support/regex/regex_submatch.h"
#include "src/string/string_length.h"

namespace LIBC_NAMESPACE_DECL {

LLVM_LIBC_FUNCTION(int, regexec,
                   (const regex_t *__restrict preg,
                    const char *__restrict string, size_t nmatch,
                    regmatch_t *__restrict pmatch, int eflags)) {
  LIBC_CRASH_ON_NULLPTR(preg);
  LIBC_CRASH_ON_NULLPTR(string);

  if ((eflags & ~(REG_NOTBOL | REG_NOTEOL | REG_STARTEND)) != 0)
    return REG_BADPAT;

  // Guard against a null internal pointer (e.g. called after regfree).
  auto *internal = static_cast<regex::RegexInternal *>(preg->__internal);
  if (!internal)
    return REG_NOMATCH;

  const bool use_startend = (eflags & REG_STARTEND) != 0;
  regoff_t base_offset = 0;
  cpp::string_view input;
  if (use_startend) {
    // BSD REG_STARTEND reads input bounds [rm_so, rm_eo) from pmatch[0]
    // without NUL-scanning string, even when nmatch == 0 or REG_NOSUB is set.
    if (pmatch == nullptr || pmatch[0].rm_so < 0 ||
        pmatch[0].rm_eo < pmatch[0].rm_so)
      return REG_INVARG;
    base_offset = pmatch[0].rm_so;
    input =
        cpp::string_view(string + base_offset,
                         static_cast<size_t>(pmatch[0].rm_eo - base_offset));
  } else {
    input = cpp::string_view(string, internal::string_length(string));
  }

  const bool want_pmatch = nmatch > 0 && !(internal->cflags & REG_NOSUB);
  if (want_pmatch)
    LIBC_CRASH_ON_NULLPTR(pmatch);
  const bool want_subgroups = want_pmatch && nmatch > 1 && preg->re_nsub > 0;

  // POSIX requires regexec to be thread-safe across concurrent calls sharing a
  // const regex_t*.  Compute string length outside the lock, serialise access
  // to internal->pool during lazy derivative evaluation, then release the lock
  // before running lock-free Antimirov fallback, submatch extraction, or
  // backreference matching.
  const int match_eflags = eflags & ~REG_STARTEND;
  auto to_match_result = [](regex::FastMatchStatus st) -> regex::MatchResult {
    switch (st) {
    case regex::FastMatchStatus::Match:
      return regex::MatchResult::Match;
    case regex::FastMatchStatus::NoMatch:
      return regex::MatchResult::NoMatch;
    case regex::FastMatchStatus::OutOfMemory:
      return regex::MatchResult::OutOfMemory;
    case regex::FastMatchStatus::FallbackNFA:
      LIBC_ASSERT(false);
      __builtin_unreachable();
    }
    LIBC_ASSERT(false);
    __builtin_unreachable();
  };

  const bool use_backtrack =
      internal->submatch && internal->submatch->has_backrefs();
  if (use_backtrack) {
    // Run the O(n) superset derivative prefilter first (trying warm read-only
    // DFACache under a shared read lock before upgrading to an exclusive write
    // lock) so non-matching inputs reject in linear time without entering the
    // backtracker.
    cpp::optional<regex::MatchResult> warm_pre;
    {
      regex::RegexReadGuard rguard(internal->lock);
      warm_pre = regex::try_match_warm(*internal, input, match_eflags);
    }
    regex::MatchResult pre_res = regex::MatchResult::NoMatch;
    if (warm_pre.has_value()) {
      pre_res = *warm_pre;
    } else {
      regex::FastMatchStatus pre_fast = regex::FastMatchStatus::NoMatch;
      {
        regex::RegexWriteGuard wguard(internal->lock);
        pre_fast = regex::match_fast(*internal, input, match_eflags);
      }
      pre_res = (pre_fast == regex::FastMatchStatus::FallbackNFA)
                    ? regex::match_antimirov(*internal, input, match_eflags)
                    : to_match_result(pre_fast);
    }
    if (pre_res == regex::MatchResult::NoMatch)
      return REG_NOMATCH;
    if (pre_res == regex::MatchResult::OutOfMemory)
      return REG_ESPACE;

    cpp::span<regmatch_t> out_pmatch =
        want_pmatch ? cpp::span<regmatch_t>(pmatch, nmatch)
                    : cpp::span<regmatch_t>();
    regex::MatchResult bt_res =
        regex::match_backtrack(*internal->submatch, input, base_offset,
                               internal->cflags, match_eflags, out_pmatch);
    switch (bt_res) {
    case regex::MatchResult::Match:
      return 0;
    case regex::MatchResult::NoMatch:
      return REG_NOMATCH;
    case regex::MatchResult::OutOfMemory:
      return REG_ESPACE;
    }
    LIBC_ASSERT(false);
    __builtin_unreachable();
  }

  regex::MatchSpan span{};
  cpp::optional<regex::MatchResult> warm_res;
  {
    regex::RegexReadGuard rguard(internal->lock);
    warm_res =
        want_pmatch
            ? regex::try_match_span_warm(*internal, input, span, match_eflags)
            : regex::try_match_warm(*internal, input, match_eflags);
  }
  regex::MatchResult res = regex::MatchResult::NoMatch;
  if (warm_res.has_value()) {
    res = *warm_res;
  } else {
    regex::FastMatchStatus fast_res = regex::FastMatchStatus::NoMatch;
    {
      regex::RegexWriteGuard wguard(internal->lock);
      fast_res =
          want_pmatch
              ? regex::match_span_fast(*internal, input, span, match_eflags)
              : regex::match_fast(*internal, input, match_eflags);
    }
    if (fast_res == regex::FastMatchStatus::FallbackNFA) {
      res = want_pmatch
                ? regex::match_span_antimirov(*internal, input, span,
                                              match_eflags)
                : regex::match_antimirov(*internal, input, match_eflags);
    } else {
      res = to_match_result(fast_res);
    }
  }
  switch (res) {
  case regex::MatchResult::Match:
    if (want_pmatch) {
      // Slots that are not filled in below report -1.
      for (size_t i = 0; i < nmatch; ++i) {
        pmatch[i].rm_so = -1;
        pmatch[i].rm_eo = -1;
      }
      LIBC_ASSERT(span.start <= span.end &&
                  span.end <=
                      static_cast<size_t>(cpp::numeric_limits<regoff_t>::max() -
                                          base_offset));
      pmatch[0].rm_so = base_offset + static_cast<regoff_t>(span.start);
      pmatch[0].rm_eo = base_offset + static_cast<regoff_t>(span.end);
      if (want_subgroups && internal->submatch) {
        const regex::CachedSubmatchNFA *cached_nfa = nullptr;
        const regex::SubmatchTree &stree = *internal->submatch;
        if (stree.root() != regex::INVALID_SUBMATCH_ID &&
            stree.get(stree.root()).fixed_len == regex::VARIABLE_LEN) {
          bool attempted = false;
          {
            regex::RegexReadGuard rguard(internal->lock);
            cached_nfa = stree.get_cached_nfa();
            attempted = stree.is_nfa_cache_attempted();
          }
          if (!attempted) {
            regex::CachedSubmatchNFA *built =
                regex::compile_cached_submatch_nfa(stree);
            {
              regex::RegexWriteGuard wguard(internal->lock);
              if (!internal->submatch->is_nfa_cache_attempted()) {
                internal->submatch->set_cached_nfa(built);
                cached_nfa = built;
                built = nullptr;
              } else {
                cached_nfa = internal->submatch->get_cached_nfa();
              }
            }
            if (built != nullptr)
              regex::destroy_cached_submatch_nfa(built);
          }
        }
        regex::MatchResult sub_res = regex::extract_submatches(
            *internal->submatch, input, span, base_offset, internal->cflags,
            match_eflags, cpp::span<regmatch_t>(pmatch, nmatch), cached_nfa);
        if (sub_res != regex::MatchResult::Match) {
          LIBC_ASSERT(sub_res == regex::MatchResult::OutOfMemory);
          return REG_ESPACE;
        }
      }
    }
    return 0;
  case regex::MatchResult::NoMatch:
    return REG_NOMATCH;
  case regex::MatchResult::OutOfMemory:
    return REG_ESPACE;
  }
  LIBC_ASSERT(false);
  __builtin_unreachable();
}

} // namespace LIBC_NAMESPACE_DECL
