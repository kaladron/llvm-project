//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Unit tests for UTF-8 multi-byte pattern and bracket range compilation.
///
//===----------------------------------------------------------------------===//

#include "src/regex/regcomp.h"
#include "src/regex/regexec.h"
#include "src/regex/regfree.h"
#include "test/UnitTest/Test.h"

#include "hdr/regex_macros.h"
#include "hdr/types/regex_t.h"
#include "hdr/types/regmatch_t.h"
#include "hdr/types/regoff_t.h"
#include "src/__support/CPP/scope.h"

using LIBC_NAMESPACE::cpp::scope_exit;

namespace {

void check_utf8(const char *pat, const char *str, int expected,
                int cflags = REG_EXTENDED | REG_NOSUB) {
  regex_t preg{};
  ASSERT_EQ(LIBC_NAMESPACE::regcomp(&preg, pat, cflags), 0)
      << "pattern " << pat << "\n";
  scope_exit free_guard([&preg] { LIBC_NAMESPACE::regfree(&preg); });
  EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, str, 0, nullptr, 0), expected);
}

} // namespace

TEST(LlvmLibcRegexUtf8Test, GreekAndEmojiRangesWithNearMisses) {
  // 2-byte Greek lowercase range [α-ω] (U+03B1..U+03C9).
  check_utf8("x[\xCE\xB1-\xCF\x89]y", "x\xCE\xB1y", 0); // α (U+03B1)
  check_utf8("x[\xCE\xB1-\xCF\x89]y", "x\xCE\xB2y", 0); // β (U+03B2)
  check_utf8("x[\xCE\xB1-\xCF\x89]y", "x\xCF\x89y", 0); // ω (U+03C9)
  // Near-misses: U+03B0 (ΰ), U+03CA (ϊ), U+0391 (Α), truncated lead, 2 chars.
  check_utf8("x[\xCE\xB1-\xCF\x89]y", "x\xCE\xB0y", REG_NOMATCH);
  check_utf8("x[\xCE\xB1-\xCF\x89]y", "x\xCF\x8Ay", REG_NOMATCH);
  check_utf8("x[\xCE\xB1-\xCF\x89]y", "x\xCE\x91y", REG_NOMATCH);
  check_utf8("x[\xCE\xB1-\xCF\x89]y", "x\xCEy", REG_NOMATCH);
  check_utf8("x[\xCE\xB1-\xCF\x89]y", "x\xCE\xB1\xCE\xB2y", REG_NOMATCH);

  // 3-byte CJK range [一-丁] (U+4E00..U+4E01) and 4-byte emoji [😀-🙏]
  // (U+1F600..U+1F64F).
  check_utf8("^[\xE4\xB8\x80-\xE4\xB8\x85]$", "\xE4\xB8\x83", 0);
  check_utf8("^[\xE4\xB8\x80-\xE4\xB8\x85]$", "\xE4\xB8\x86", REG_NOMATCH);
  check_utf8("^[\xF0\x9F\x98\x80-\xF0\x9F\x99\x8F]$", "\xF0\x9F\x98\x80", 0);
  check_utf8("^[\xF0\x9F\x98\x80-\xF0\x9F\x99\x8F]$", "\xF0\x9F\x99\x8F", 0);
  check_utf8("^[\xF0\x9F\x98\x80-\xF0\x9F\x99\x8F]$", "\xF0\x9F\x99\x90",
             REG_NOMATCH);

  // Quantified standalone multi-byte UTF-8 atoms repeat the whole code point.
  check_utf8("^\xCE\xB1+$", "\xCE\xB1\xCE\xB1\xCE\xB1", 0);
  check_utf8("^\xCE\xB1+$", "\xCE\xB1\xB1", REG_NOMATCH);
  check_utf8("^\xF0\x9F\x98\x80?$", "", 0);
  check_utf8("^\xF0\x9F\x98\x80?$", "\xF0\x9F\x98\x80", 0);
  check_utf8("^\xF0\x9F\x98\x80?$", "\xF0\x9F\x98", REG_NOMATCH);
}

TEST(LlvmLibcRegexUtf8Test, BoundariesSurrogateSkipMixedHyphenAndNegation) {
  // Mixed ASCII/UTF-8 hyphen endpoint: [--\u00FF] spans '-' (0x2D) .. U+00FF.
  check_utf8("^[--\xC3\xBF]$", "-", 0);
  check_utf8("^[--\xC3\xBF]$", "a", 0);
  check_utf8("^[--\xC3\xBF]$", "\x7F", 0);
  check_utf8("^[--\xC3\xBF]$", "\xC2\x80", 0); // U+0080
  check_utf8("^[--\xC3\xBF]$", "\xC3\xBF", 0); // U+00FF
  check_utf8("^[--\xC3\xBF]$", ",", REG_NOMATCH);
  check_utf8("^[--\xC3\xBF]$", "\xC4\x80", REG_NOMATCH); // U+0100

  // Range spanning all UTF-8 lengths [U+007F..U+10FFFF] hits every band
  // boundary and strictly skips UTF-16 surrogates (U+D800..U+DFFF).
  const char *full_range = "^[\x7F-\xF4\x8F\xBF\xBF]$";
  check_utf8(full_range, "\x7F", 0);             // U+007F
  check_utf8(full_range, "\xC2\x80", 0);         // U+0080
  check_utf8(full_range, "\xDF\xBF", 0);         // U+07FF
  check_utf8(full_range, "\xE0\xA0\x80", 0);     // U+0800
  check_utf8(full_range, "\xED\x9F\xBF", 0);     // U+D7FF
  check_utf8(full_range, "\xEE\x80\x80", 0);     // U+E000
  check_utf8(full_range, "\xEF\xBF\xBF", 0);     // U+FFFF
  check_utf8(full_range, "\xF0\x90\x80\x80", 0); // U+10000
  check_utf8(full_range, "\xF4\x8F\xBF\xBF", 0); // U+10FFFF
  check_utf8(full_range, "\xED\xA0\x80", REG_NOMATCH); // U+D800 surrogate
  check_utf8(full_range, "\xED\xBF\xBF", REG_NOMATCH); // U+DFFF surrogate
  check_utf8(full_range, "\x7E", REG_NOMATCH);

  // Negated multi-byte bracket [^α].
  check_utf8("^[^\xCE\xB1]$", "a", 0);
  check_utf8("^[^\xCE\xB1]$", "\xCE\xB2", 0);
  check_utf8("^[^\xCE\xB1]$", "\xCE\xB1", REG_NOMATCH);
  check_utf8("^[^\xCE\xB1]$", "\n", REG_NOMATCH,
             REG_EXTENDED | REG_NEWLINE | REG_NOSUB);
}

TEST(LlvmLibcRegexUtf8Test, RawFallbackSubmatchAndErrors) {
  // Invalid high UTF-8 bytes fall back cleanly to raw single-byte matching.
  check_utf8("^[\x80-\xFF]+$", "\x80\xFE\xFF", 0);
  check_utf8("^\xFF+$", "\xFF\xFF", 0);
  check_utf8("^[\xCE]$", "\xCE", 0);

  // Reversed multi-byte UTF-8 range returns REG_ERANGE.
  {
    regex_t preg{};
    EXPECT_EQ(LIBC_NAMESPACE::regcomp(&preg, "[\xCF\x89-\xCE\xB1]",
                                      REG_EXTENDED),
              REG_ERANGE);
    LIBC_NAMESPACE::regfree(&preg);
  }

  // Submatch capture over multi-byte UTF-8 groups reports exact byte offsets.
  {
    regex_t preg{};
    ASSERT_EQ(LIBC_NAMESPACE::regcomp(
                  &preg, "([\xCE\xB1-\xCF\x89]+)-([\xF0\x9F\x98\x80-\xF0\x9F\x99\x8F]+)",
                  REG_EXTENDED),
              0);
    scope_exit free_guard([&preg] { LIBC_NAMESPACE::regfree(&preg); });
    regmatch_t pm[3] = {};
    ASSERT_EQ(LIBC_NAMESPACE::regexec(
                  &preg, "x\xCE\xB1\xCE\xB2-\xF0\x9F\x98\x80y", 3, pm, 0),
              0);
    EXPECT_EQ(pm[0].rm_so, regoff_t(1));
    EXPECT_EQ(pm[0].rm_eo, regoff_t(10));
    EXPECT_EQ(pm[1].rm_so, regoff_t(1));
    EXPECT_EQ(pm[1].rm_eo, regoff_t(5));
    EXPECT_EQ(pm[2].rm_so, regoff_t(6));
    EXPECT_EQ(pm[2].rm_eo, regoff_t(10));
  }
}
