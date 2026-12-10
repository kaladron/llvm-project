//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Regular expression parser interface.
///
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIBC_SRC___SUPPORT_REGEX_REGEX_PARSER_H
#define LLVM_LIBC_SRC___SUPPORT_REGEX_REGEX_PARSER_H

#include "src/__support/CPP/string_view.h"
#include "src/__support/error_or.h"
#include "src/__support/macros/config.h"
#include "src/__support/regex/regex_ast.h"
#include "src/__support/regex/regex_expr_pool.h"
#include "src/__support/regex/regex_submatch.h"

namespace LIBC_NAMESPACE_DECL {
namespace regex {

// Parses a POSIX Basic (BRE) or Extended (ERE) Regular Expression into the
// given ExprPool according to cflags (REG_EXTENDED, REG_NOSPEC, REG_ICASE,
// REG_NEWLINE).  Optionally populates out_re_nsub with the count of
// parenthesised subexpressions and builds out_submatch when non-null.
// When utf8_mode is false (C/POSIX locale), '.', '[^...]', '\D'/'\S'/'\W',
// literals, and collating elements operate byte-wise; when utf8_mode is true
// (UTF-8 locale), they operate uniformly on valid UTF-8 code points.
ErrorOr<ExprId> parse_regex(cpp::string_view pattern, int cflags,
                            ExprPool &pool, size_t *out_re_nsub = nullptr,
                            SubmatchTree *out_submatch = nullptr,
                            bool utf8_mode = false);

// Compatibility alias for tests calling the ERE entry point directly.
inline ErrorOr<ExprId> parse_ere(cpp::string_view pattern, int cflags,
                                 ExprPool &pool, size_t *out_re_nsub = nullptr,
                                 SubmatchTree *out_submatch = nullptr,
                                 bool utf8_mode = false) {
  return parse_regex(pattern, cflags, pool, out_re_nsub, out_submatch,
                     utf8_mode);
}

} // namespace regex
} // namespace LIBC_NAMESPACE_DECL

#endif // LLVM_LIBC_SRC___SUPPORT_REGEX_REGEX_PARSER_H
