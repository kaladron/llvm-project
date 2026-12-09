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
#include "src/__support/CPP/algorithm.h"
#include "src/__support/CPP/limits.h"
#include "src/__support/CPP/mutex.h"
#include "src/__support/CPP/span.h"
#include "src/__support/CPP/string_view.h"
#include "src/__support/common.h"
#include "src/__support/libc_assert.h"
#include "src/__support/macros/config.h"
#include "src/__support/macros/null_check.h"
#include "src/__support/regex/regex_internal.h"
#include "src/__support/regex/regex_matcher.h"
#include "src/__support/regex/regex_submatch.h"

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
    input = cpp::string_view(string);
  }

  const bool want_pmatch = nmatch > 0 && !(internal->cflags & REG_NOSUB);
  if (want_pmatch)
    LIBC_CRASH_ON_NULLPTR(pmatch);
  // TODO: Enable repeated capturing groups in the follow-up change.  Until
  // then, fail closed with REG_BADPAT on match whenever a requested group is
  // enclosed inside a repetition with max > 1.
  const bool want_subgroups = want_pmatch && nmatch > 1 && preg->re_nsub > 0;
  bool unsupported_repeated_group = false;
  if (want_subgroups && internal->submatch) {
    const size_t k = cpp::min(nmatch - 1, preg->re_nsub);
    for (size_t g = 1; g <= k; ++g) {
      if (internal->submatch->is_group_repeated(g)) {
        unsupported_repeated_group = true;
        break;
      }
    }
  }
  const bool need_span = want_pmatch && !unsupported_repeated_group;

  // POSIX requires regexec to be thread-safe across concurrent calls sharing a
  // const regex_t*.  Compute string length outside the lock, serialise access
  // to internal->pool during lazy derivative evaluation, then release the lock
  // before running lock-free submatch extraction and writing caller pmatch.
  const int match_eflags = eflags & ~REG_STARTEND;
  regex::MatchSpan span{};
  regex::MatchResult res = regex::MatchResult::NoMatch;
  {
    cpp::lock_guard guard(internal->lock);
    res = need_span ? regex::match_span(*internal, input, span, match_eflags)
                    : regex::match(*internal, input, match_eflags);
  }
  switch (res) {
  case regex::MatchResult::Match:
    if (want_pmatch) {
      // Slots that are not filled in below report -1.
      for (size_t i = 0; i < nmatch; ++i) {
        pmatch[i].rm_so = -1;
        pmatch[i].rm_eo = -1;
      }
      if (unsupported_repeated_group)
        return REG_BADPAT;
      LIBC_ASSERT(span.start <= span.end &&
                  span.end <=
                      static_cast<size_t>(cpp::numeric_limits<regoff_t>::max() -
                                          base_offset));
      pmatch[0].rm_so = base_offset + static_cast<regoff_t>(span.start);
      pmatch[0].rm_eo = base_offset + static_cast<regoff_t>(span.end);
      if (want_subgroups && internal->submatch) {
        regex::MatchResult sub_res = regex::extract_submatches(
            *internal->submatch, internal->pool, input, span, base_offset,
            internal->cflags, match_eflags,
            cpp::span<regmatch_t>(pmatch, nmatch));
        if (sub_res == regex::MatchResult::OutOfMemory)
          return REG_ESPACE;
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
