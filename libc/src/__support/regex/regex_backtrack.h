//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Bounded-step leftmost-longest POSIX backreference matching interface.
///
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIBC_SRC___SUPPORT_REGEX_REGEX_BACKTRACK_H
#define LLVM_LIBC_SRC___SUPPORT_REGEX_REGEX_BACKTRACK_H

#include "hdr/types/regmatch_t.h"
#include "hdr/types/regoff_t.h"
#include "hdr/types/size_t.h"
#include "src/__support/CPP/span.h"
#include "src/__support/CPP/string_view.h"
#include "src/__support/macros/config.h"
#include "src/__support/regex/regex_ast.h"
#include "src/__support/regex/regex_submatch.h"

#ifndef LIBC_CONF_REGEX_BACKTRACK_LIMIT
#define LIBC_CONF_REGEX_BACKTRACK_LIMIT 100000
#endif

namespace LIBC_NAMESPACE_DECL {
namespace regex {

/// Maximum POSIX backreference index (\1..\9).
inline constexpr size_t MAX_BACKREFS = 9;

/// Runs bounded-step leftmost-longest POSIX matching for a pattern containing
/// backreferences (\1-\9).  Reads only immutable Gen-0 SubmatchTree data and
/// allocates bounded caller-local scratch buffers so it can run lock-free
/// outside any lock on RegexInternal::pool.
///
/// When pmatch is non-empty and MatchResult::Match is returned, populates
/// pmatch[0] with the whole-match span and pmatch[1..min(pmatch.size()-1,
/// tree.num_groups())] with subgroup offsets (adjusted by base_offset), setting
/// unused or non-participating slots to {-1, -1}.  Returns
/// MatchResult::OutOfMemory when the step budget or scratch limit is exceeded.
MatchResult match_backtrack(const SubmatchTree &tree, cpp::string_view input,
                            regoff_t base_offset, int cflags, int eflags,
                            cpp::span<regmatch_t> pmatch);

} // namespace regex
} // namespace LIBC_NAMESPACE_DECL

#endif // LLVM_LIBC_SRC___SUPPORT_REGEX_REGEX_BACKTRACK_H
