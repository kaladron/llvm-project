//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Unit tests for C-locale byte semantics and UTF-8 locale plumbing.
///
//===----------------------------------------------------------------------===//

#include "hdr/regex_macros.h"
#include "hdr/types/regex_t.h"
#include "hdr/types/regmatch_t.h"
#include "hdr/types/regoff_t.h"
#include "src/__support/CPP/scope.h"
#include "src/__support/CPP/span.h"
#include "src/__support/CPP/string_view.h"
#include "src/__support/regex/regex_expr_pool.h"
#include "src/__support/regex/regex_matcher.h"
#include "src/__support/regex/regex_parser.h"
#include "src/__support/regex/regex_submatch.h"
#include "src/regex/regcomp.h"
#include "src/regex/regexec.h"
#include "src/regex/regfree.h"
#include "test/UnitTest/Test.h"

using LIBC_NAMESPACE::cpp::scope_exit;
using LIBC_NAMESPACE::cpp::span;
using LIBC_NAMESPACE::cpp::string_view;
using LIBC_NAMESPACE::regex::ExprId;
using LIBC_NAMESPACE::regex::ExprPool;
using LIBC_NAMESPACE::regex::MatchResult;
using LIBC_NAMESPACE::regex::MatchSpan;
using LIBC_NAMESPACE::regex::SubmatchTree;

namespace {

void check_c_locale(const char *pat, const char *str, int expected,
                    int cflags = REG_EXTENDED | REG_NOSUB) {
  regex_t preg{};
  ASSERT_EQ(LIBC_NAMESPACE::regcomp(&preg, pat, cflags), 0)
      << "pattern " << pat << "\n";
  scope_exit free_guard([&preg] { LIBC_NAMESPACE::regfree(&preg); });
  EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, str, 0, nullptr, 0), expected)
      << "pattern " << pat << "\n";
}

void check_utf8(const char *pat, const char *str, MatchResult expected,
                int cflags = REG_EXTENDED | REG_NOSUB) {
  ExprPool pool;
  auto root = LIBC_NAMESPACE::regex::parse_regex(
      string_view(pat), cflags, pool, nullptr, nullptr, /*utf8_mode=*/true);
  ASSERT_TRUE(root.has_value()) << "pattern " << pat << "\n";
  EXPECT_EQ(LIBC_NAMESPACE::regex::match(pool, *root, string_view(str), cflags),
            expected)
      << "pattern " << pat << "\n";
}

} // namespace

TEST(LlvmLibcRegexUtf8Test, CLocaleConsistentByteSemantics) {
  // In the default C locale, '.', '[^...]', and '\D'/'\S'/'\W' operate
  // consistently byte-wise (matching glibc LC_ALL=C).
  check_c_locale("^.$", "\xFF", 0);
  check_c_locale("^.$", "\xC3\xA9", REG_NOMATCH);
  check_c_locale("^[^a]$", "\xFF", 0);
  check_c_locale("^[^a]$", "\xC3\xBC", REG_NOMATCH);
  check_c_locale("^[^\xC3\xA9]$", "\xFF", 0);
  check_c_locale("^[^\xC3\xA9]$", "\xC3\xBC", REG_NOMATCH);
  // Explicit raw high byte in a negated C-locale bracket is excluded.
  check_c_locale("^[^\xC3\xA9\xFF]$", "\xFF", REG_NOMATCH);
  check_c_locale("a.b",
                 "a\xC3\xA9"
                 "b",
                 REG_NOMATCH);
  check_c_locale("a.*b",
                 "a\xFF"
                 "b",
                 0);
  check_c_locale("^[\x80-\xFF]+$", "\x80\xFE\xFF", 0);
  check_c_locale("^\xFF+$", "\xFF\xFF", 0);
  check_c_locale("^[\xCE]$", "\xCE", 0);
}

TEST(LlvmLibcRegexUtf8Test, Utf8ModeCodePointConsistencyAndRanges) {
  // In utf8_mode == true, '.', '[^a]', '[^é]', and '\W'/'\D'/'\S' all match
  // valid UTF-8 code points and reject invalid raw high bytes (matching glibc
  // LC_ALL=C.UTF-8).
  check_utf8("^.$", "\xC3\xA9", MatchResult::Match);
  check_utf8("^.$", "\xFF", MatchResult::NoMatch);
  check_utf8("a.b",
             "a\xC3\xA9"
             "b",
             MatchResult::Match);
  check_utf8("^[^a]$", "\xC3\xBC", MatchResult::Match);
  check_utf8("^[^a]$", "\xFF", MatchResult::NoMatch);
  check_utf8("^[^\xC3\xA9]$", "\xC3\xBC", MatchResult::Match);
  check_utf8("^[^\xC3\xA9]$", "\xFF", MatchResult::NoMatch);
  check_utf8("^[^\xC3\xA9]$", "\xC3\xA9", MatchResult::NoMatch);
  check_utf8(R"(^\W$)", "\xC3\xA9", MatchResult::Match);
  check_utf8(R"(^\W$)", "\xFF", MatchResult::NoMatch);
  check_utf8(R"(^\D$)", "\xC3\xA9", MatchResult::Match);
  check_utf8(R"(^\S$)", "\xC3\xA9", MatchResult::Match);

  // Explicit invalid raw high byte inside a negated UTF-8 bracket is rejected
  // rather than silently dropped.
  {
    ExprPool pool;
    auto err = LIBC_NAMESPACE::regex::parse_regex(
        string_view("[^\xC3\xA9\xFF]"), REG_EXTENDED, pool, nullptr, nullptr,
        /*utf8_mode=*/true);
    ASSERT_FALSE(err.has_value());
    EXPECT_EQ(err.error(), REG_BADPAT);
  }

  // Multi-byte equivalence class [[=é=]] and collating symbol [[.é.]].
  check_utf8("^[[=\xC3\xA9=]]$", "\xC3\xA9", MatchResult::Match);
  check_utf8("^[[=\xC3\xA9=]]$", "\xC3\xBC", MatchResult::NoMatch);
  check_utf8("^[[.\xC3\xA9.]]$", "\xC3\xA9", MatchResult::Match);
  check_utf8("^[[.\xCE\xB1.]-[.\xCF\x89.]]$", "\xCE\xB2", MatchResult::Match);
  check_utf8("^[[.\xCE\xB1.]-[.\xCF\x89.]]$", "\xCE\xB0", MatchResult::NoMatch);

  // 2-byte Greek lowercase range [α-ω] (U+03B1..U+03C9).
  check_utf8("x[\xCE\xB1-\xCF\x89]y", "x\xCE\xB1y", MatchResult::Match);
  check_utf8("x[\xCE\xB1-\xCF\x89]y", "x\xCE\xB2y", MatchResult::Match);
  check_utf8("x[\xCE\xB1-\xCF\x89]y", "x\xCF\x89y", MatchResult::Match);
  check_utf8("x[\xCE\xB1-\xCF\x89]y", "x\xCE\xB0y", MatchResult::NoMatch);
  check_utf8("x[\xCE\xB1-\xCF\x89]y", "x\xCF\x8Ay", MatchResult::NoMatch);
  check_utf8("x[\xCE\xB1-\xCF\x89]y", "x\xCEy", MatchResult::NoMatch);

  // 3-byte CJK and 4-byte emoji ranges plus quantified multi-byte atoms.
  check_utf8("^[\xE4\xB8\x80-\xE4\xB8\x85]$", "\xE4\xB8\x83",
             MatchResult::Match);
  check_utf8("^[\xE4\xB8\x80-\xE4\xB8\x85]$", "\xE4\xB8\x86",
             MatchResult::NoMatch);
  check_utf8("^[\xF0\x9F\x98\x80-\xF0\x9F\x99\x8F]$", "\xF0\x9F\x98\x80",
             MatchResult::Match);
  check_utf8("^[\xF0\x9F\x98\x80-\xF0\x9F\x99\x8F]$", "\xF0\x9F\x99\x90",
             MatchResult::NoMatch);
  check_utf8("^\xCE\xB1+$", "\xCE\xB1\xCE\xB1\xCE\xB1", MatchResult::Match);
  check_utf8("^\xCE\xB1+$", "\xCE\xB1\xB1", MatchResult::NoMatch);
  check_utf8("^\xF0\x9F\x98\x80?$", "\xF0\x9F\x98\x80", MatchResult::Match);
  check_utf8("^\xF0\x9F\x98\x80?$", "\xF0\x9F\x98", MatchResult::NoMatch);
}

TEST(LlvmLibcRegexUtf8Test, SurrogateSkipManyRangesSubmatchAndErrors) {
  // Range spanning [U+007F..U+10FFFF] strictly skips surrogates D800..DFFF.
  const char *full_range = "^[\x7F-\xF4\x8F\xBF\xBF]$";
  check_utf8(full_range, "\x7F", MatchResult::Match);
  check_utf8(full_range, "\xC2\x80", MatchResult::Match);
  check_utf8(full_range, "\xED\x9F\xBF", MatchResult::Match);
  check_utf8(full_range, "\xEE\x80\x80", MatchResult::Match);
  check_utf8(full_range, "\xF4\x8F\xBF\xBF", MatchResult::Match);
  check_utf8(full_range, "\xED\xA0\x80", MatchResult::NoMatch);
  check_utf8(full_range, "\xED\xBF\xBF", MatchResult::NoMatch);

  // Negated multi-byte bracket with REG_NEWLINE excludes '\n'.
  check_utf8("^[^\xCE\xB1]$", "\n", MatchResult::NoMatch,
             REG_EXTENDED | REG_NEWLINE | REG_NOSUB);

  // More than 256 adjacent multi-byte members compact via sort_and_merge()
  // instead of hitting REG_ESPACE prematurely.
  char big_bracket[3 + 300 * 3 + 2];
  size_t pos = 0;
  big_bracket[pos++] = '^';
  big_bracket[pos++] = '[';
  for (uint32_t i = 0; i < 300; ++i) {
    const uint32_t cp = 0x4E00u + i; // 3-byte CJK U+4E00..U+4F2B
    big_bracket[pos++] = static_cast<char>(0xE0u | ((cp >> 12) & 0x0Fu));
    big_bracket[pos++] = static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu));
    big_bracket[pos++] = static_cast<char>(0x80u | (cp & 0x3Fu));
  }
  big_bracket[pos++] = ']';
  big_bracket[pos++] = '$';
  big_bracket[pos] = '\0';
  check_utf8(big_bracket, "\xE4\xB8\x80", MatchResult::Match); // U+4E00
  check_utf8(big_bracket, "\xE4\xBC\xAB", MatchResult::Match); // U+4F2B
  check_utf8(big_bracket, "\xE4\xBC\xAC", MatchResult::NoMatch);

  // Reversed multi-byte UTF-8 range returns REG_ERANGE.
  {
    ExprPool pool;
    auto err = LIBC_NAMESPACE::regex::parse_regex(
        string_view("[\xCF\x89-\xCE\xB1]"), REG_EXTENDED, pool, nullptr,
        nullptr, /*utf8_mode=*/true);
    ASSERT_FALSE(err.has_value());
    EXPECT_EQ(err.error(), REG_ERANGE);
  }

  // Submatch capture over multi-byte UTF-8 groups reports exact byte offsets.
  {
    ExprPool pool;
    SubmatchTree sub;
    size_t nsub = 0;
    auto root = LIBC_NAMESPACE::regex::parse_regex(
        string_view(
            "([\xCE\xB1-\xCF\x89]+)-([\xF0\x9F\x98\x80-\xF0\x9F\x99\x8F]+)"),
        REG_EXTENDED, pool, &nsub, &sub, /*utf8_mode=*/true);
    ASSERT_TRUE(root.has_value());
    auto rev = LIBC_NAMESPACE::regex::reverse_expr(*root, pool);
    ASSERT_TRUE(rev.has_value());
    ASSERT_TRUE(pool.freeze_compile_generation());
    const string_view input("x\xCE\xB1\xCE\xB2-\xF0\x9F\x98\x80y");
    MatchSpan ms{};
    ASSERT_EQ(LIBC_NAMESPACE::regex::match_span(pool, *root, *rev, input, ms,
                                                REG_EXTENDED, 0),
              MatchResult::Match);
    regmatch_t pm[3] = {
        {static_cast<regoff_t>(ms.start), static_cast<regoff_t>(ms.end)},
        {-1, -1},
        {-1, -1}};
    ASSERT_EQ(LIBC_NAMESPACE::regex::extract_submatches(
                  sub, input, ms, 0, REG_EXTENDED, 0, span<regmatch_t>(pm, 3)),
              MatchResult::Match);
    EXPECT_EQ(pm[0].rm_so, regoff_t(1));
    EXPECT_EQ(pm[0].rm_eo, regoff_t(10));
    EXPECT_EQ(pm[1].rm_so, regoff_t(1));
    EXPECT_EQ(pm[1].rm_eo, regoff_t(5));
    EXPECT_EQ(pm[2].rm_so, regoff_t(6));
    EXPECT_EQ(pm[2].rm_eo, regoff_t(10));
  }
}
