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
#include "src/string/string_utils.h"

namespace LIBC_NAMESPACE_DECL {

namespace {

// Early raw-input DoS guard rejecting megabyte patterns (e.g. redundant
// bracket elements) before allocating RegexInternal or running an unbounded
// strlen.  Structural AST capacity is independently bounded by
// ExprPool::MAX_NODE_LIMIT (10,000 nodes), which caps literal/REG_NOSPEC
// patterns to ~10 KB since each byte currently interns a Concat node.
// TODO: Represent long literal runs compactly (e.g. a LiteralRun node) so
// REG_NOSPEC / literal patterns can scale up to MAX_PATTERN_BYTES.
constexpr size_t MAX_PATTERN_BYTES = 64 * 1024;

// Scans pattern for an unescaped backslash followed by '1'-'9' outside bracket
// expressions, avoiding unnecessary SubmatchTree allocation for REG_NOSUB
// patterns containing literal "\\1" or "[\1]".
static bool has_potential_backref(cpp::string_view p) {
  for (size_t i = 0; i < p.size(); ++i) {
    const char c = p[i];
    if (c == '[') {
      // Advance past a POSIX bracket expression, matching parse_bracket_expr:
      // optional single leading '^', optional literal ']' in first position,
      // and nested [:...:], [=...=], and [....] sub-elements.
      ++i;
      if (i < p.size() && p[i] == '^')
        ++i;
      bool first = true;
      while (i < p.size()) {
        if (p[i] == ']' && !first)
          break;
        first = false;
        if (p[i] == '[' && i + 1 < p.size() &&
            (p[i + 1] == ':' || p[i + 1] == '=' || p[i + 1] == '.')) {
          const char delim = p[i + 1];
          size_t j = i + 2;
          while (j + 1 < p.size() && !(p[j] == delim && p[j + 1] == ']'))
            ++j;
          if (j + 1 >= p.size())
            return false; // Unclosed sub-element; parser returns REG_EBRACK.
          i = j + 2;
          continue;
        }
        ++i;
      }
      if (i >= p.size())
        return false; // Unclosed bracket; parser returns REG_EBRACK.
      continue;
    }
    if (c == '\\' && i + 1 < p.size()) {
      const char next = p[i + 1];
      if (next >= '1' && next <= '9')
        return true;
      ++i; // Skip escaped byte (including '\\').
    }
  }
  return false;
}

} // namespace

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

  if ((cflags &
       ~(REG_EXTENDED | REG_ICASE | REG_NOSUB | REG_NEWLINE | REG_NOSPEC)) != 0)
    return REG_BADPAT;
  // Match BSD semantics: REG_NOSPEC and REG_EXTENDED are mutually exclusive.
  if ((cflags & (REG_EXTENDED | REG_NOSPEC)) == (REG_EXTENDED | REG_NOSPEC))
    return REG_INVARG;

  const size_t pattern_len = internal::strnlen(pattern, MAX_PATTERN_BYTES + 1);
  if (pattern_len > MAX_PATTERN_BYTES)
    return REG_ESPACE;

  auto internal = make_unique<regex::RegexInternal>();
  if (!internal)
    return REG_ESPACE;

  const cpp::string_view pattern_view(pattern, pattern_len);
  cpp::unique_ptr<regex::SubmatchTree> submatch;
  // Build SubmatchTree when submatch offsets may be requested and the pattern
  // contains '(' (covering both ERE '(' and BRE '\('), or whenever a potential
  // backreference (\1-\9) is present (even under REG_NOSUB).
  if (!(cflags & REG_NOSPEC) &&
      ((!(cflags & REG_NOSUB) &&
        pattern_view.find_first_of('(') != cpp::string_view::npos) ||
       has_potential_backref(pattern_view))) {
    auto sm = make_unique<regex::SubmatchTree>();
    if (!sm)
      return REG_ESPACE;
    submatch = sm.take_unique();
  }

  size_t re_nsub = 0;
  // TODO: Set utf8_mode = (MB_CUR_MAX > 1) once UTF-8 locale support lands.
  constexpr bool utf8_mode = false;
  ErrorOr<regex::ExprId> root =
      regex::parse_regex(pattern_view, cflags, internal->pool, &re_nsub,
                         submatch.get(), utf8_mode);
  if (!root.has_value())
    return root.error();

  const bool has_backrefs = (submatch && submatch->has_backrefs());
  // Build the reversed AST unless REG_NOSUB is set or backreference matching
  // will handle span extraction directly.  Grant a dedicated reverse allowance
  // so reversed_root does not halve the forward pattern node budget.
  if (!has_backrefs && !(cflags & REG_NOSUB)) {
    internal->pool.grant_reverse_allowance();
    ErrorOr<regex::ExprId> rev = regex::reverse_expr(*root, internal->pool);
    if (!rev.has_value())
      return rev.error();
    internal->reversed_root = *rev;
  }
  if (!internal->pool.freeze_compile_generation())
    return REG_ESPACE;
  if (has_backrefs || (!(cflags & REG_NOSUB) && re_nsub > 0))
    internal->submatch = cpp::move(submatch);

  internal->root = *root;
  internal->cflags = cflags;
  // Extract a required leading single-byte literal for SIMD skip-ahead.
  internal->has_prefix_byte =
      regex::extract_prefix_byte(internal->pool, *root, internal->prefix_byte);
  preg->__internal = internal.release();
  preg->re_nsub = re_nsub;
  return 0;
}

} // namespace LIBC_NAMESPACE_DECL
