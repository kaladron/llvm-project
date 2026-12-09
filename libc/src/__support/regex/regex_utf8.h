//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// UTF-8 decoding and byte-level range trie compilation for regular
/// expressions.
///
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIBC_SRC___SUPPORT_REGEX_REGEX_UTF8_H
#define LLVM_LIBC_SRC___SUPPORT_REGEX_REGEX_UTF8_H

#include "hdr/types/char32_t.h"
#include "hdr/types/size_t.h"
#include "src/__support/CPP/string_view.h"
#include "src/__support/error_or.h"
#include "src/__support/macros/config.h"
#include "src/__support/regex/regex_ast.h"
#include "src/__support/regex/regex_expr_pool.h"
#include "src/__support/regex/regex_submatch.h"

namespace LIBC_NAMESPACE_DECL {
namespace regex {

/// Decodes one canonical UTF-8 code point at the start of s using
/// CharacterConverter.  Returns false on empty input, truncated sequences,
/// invalid continuation bytes, overlong encodings, surrogates (U+D800..U+DFFF),
/// or code points above U+10FFFF.
bool decode_utf8_prefix(cpp::string_view s, char32_t &out_cp, size_t &out_len);

/// Compiles a single valid UTF-8 code point into a byte-level Concat chain in
/// pool (and optionally submatch, writing the resulting SubmatchId to out_sub).
ErrorOr<ExprId> compile_utf8_codepoint(char32_t cp, ExprPool &pool,
                                       SubmatchTree *submatch,
                                       SubmatchId *out_sub);

/// Compiles an inclusive Unicode code-point range [lo, hi] (with lo >= 0x80 and
/// hi <= 0x10FFFF, automatically skipping UTF-16 surrogates U+D800..U+DFFF)
/// into a canonical byte-level prefix/continuation trie in pool (and optionally
/// submatch).
ErrorOr<ExprId> compile_utf8_range(char32_t lo, char32_t hi, ExprPool &pool,
                                   SubmatchTree *submatch, SubmatchId *out_sub);

} // namespace regex
} // namespace LIBC_NAMESPACE_DECL

#endif // LLVM_LIBC_SRC___SUPPORT_REGEX_REGEX_UTF8_H
