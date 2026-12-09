//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Implementation of regcomp.
///
//===----------------------------------------------------------------------===//

#include "src/regex/regcomp.h"

#include "hdr/regex_macros.h"
#include "hdr/types/size_t.h"
#include "src/__support/CPP/string_view.h"
#include "src/__support/CPP/unique_ptr.h"
#include "src/__support/CPP/utility.h"
#include "src/__support/checked_ptr.h"
#include "src/__support/common.h"
#include "src/__support/error_or.h"
#include "src/__support/macros/config.h"
#include "src/__support/macros/null_check.h"
#include "src/__support/regex/regex_ast.h"
#include "src/__support/regex/regex_internal.h"
#include "src/__support/regex/regex_matcher.h"
#include "src/__support/regex/regex_parser.h"
#include "src/__support/regex/regex_submatch.h"

namespace LIBC_NAMESPACE_DECL {

LLVM_LIBC_FUNCTION(int, regcomp,
                   (regex_t *__restrict preg, const char *__restrict pattern,
                    int cflags)) {
  LIBC_CRASH_ON_NULLPTR(preg);
  LIBC_CRASH_ON_NULLPTR(pattern);

  // Note: POSIX requires callers to call regfree() before reusing a preg
  // object.  We therefore do not attempt to free any previous __internal here
  // as preg is uninitialised on first use and the pointer would be garbage.
  // However, we clear __internal and re_nsub immediately so calling regfree()
  // after a failed regcomp() is guaranteed to be a safe no-op.
  preg->__internal = nullptr;
  preg->re_nsub = 0;

  // TODO: Enable BRE (!(cflags & REG_EXTENDED)) in a subsequent patch.
  if ((cflags &
       ~(REG_EXTENDED | REG_ICASE | REG_NOSUB | REG_NEWLINE | REG_NOSPEC)) != 0)
    return REG_BADPAT;
  if (!(cflags & REG_EXTENDED) && !(cflags & REG_NOSPEC))
    return REG_BADPAT;

  auto internal = make_unique<regex::RegexInternal>();
  if (!internal)
    return REG_ESPACE;

  const cpp::string_view pattern_view(pattern);
  cpp::unique_ptr<regex::SubmatchTree> submatch;
  // Skip building SubmatchTree when REG_NOSUB/REG_NOSPEC is set or the pattern
  // contains no '(' (which covers both ERE '(' and BRE '\(').
  if (!(cflags & REG_NOSUB) && !(cflags & REG_NOSPEC) &&
      pattern_view.find_first_of('(') != cpp::string_view::npos) {
    auto sm = make_unique<regex::SubmatchTree>();
    if (!sm)
      return REG_ESPACE;
    submatch = sm.take_unique();
  }

  size_t re_nsub = 0;
  ErrorOr<regex::ExprId> root = regex::parse_ere(
      pattern_view, cflags, internal->pool, &re_nsub, submatch.get());
  if (!root.has_value())
    return root.error();

  // Build the reversed AST unless REG_NOSUB is set, because regexec needs it to
  // report match offsets.
  // TODO: The reversed AST shares the pool's node limit with the forward AST,
  // so a large pattern can fail here with REG_ESPACE although it compiles with
  // REG_NOSUB.  This limit is known and accepted for now.  Give the reversed
  // AST its own node budget.
  if (!(cflags & REG_NOSUB)) {
    ErrorOr<regex::ExprId> rev = regex::reverse_expr(*root, internal->pool);
    if (!rev.has_value())
      return rev.error();
    internal->reversed_root = *rev;
    if (re_nsub > 0)
      internal->submatch = cpp::move(submatch);
  }

  internal->root = *root;
  internal->cflags = cflags;
  preg->__internal = internal.release();
  preg->re_nsub = re_nsub;
  return 0;
}

} // namespace LIBC_NAMESPACE_DECL
