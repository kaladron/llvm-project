//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Unit tests for POSIX Basic Regular Expressions (BRE) and GNU BRE extensions.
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
#include "hdr/types/size_t.h"
#include "src/__support/CPP/scope.h"

using LIBC_NAMESPACE::cpp::scope_exit;

TEST(LlvmLibcRegexBreTest, UnescapedEreMetacharactersAreLiteral) {
  auto check = [](const char *pat, const char *good, const char *bad1,
                  const char *bad2 = nullptr) {
    regex_t preg{};
    ASSERT_EQ(LIBC_NAMESPACE::regcomp(&preg, pat, REG_NOSUB), 0)
        << "pattern " << pat << "\n";
    scope_exit free_guard([&preg] { LIBC_NAMESPACE::regfree(&preg); });
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, good, 0, nullptr, 0), 0);
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, bad1, 0, nullptr, 0), REG_NOMATCH);
    if (bad2 != nullptr)
      EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, bad2, 0, nullptr, 0),
                REG_NOMATCH);
  };

  check("a+b", "a+b", "aab", "ab");
  check("a?b", "a?b", "ab", "b");
  check("a|b", "a|b", "a", "b");
  check("(ab)", "(ab)", "ab");
  check("a{2}", "a{2}", "aa");
  check("{", "{", "a");
  check("}", "}", "a");
  check(")", ")", "a");
}

TEST(LlvmLibcRegexBreTest, GroupingAndSubmatchCapture) {
  // Basic BRE grouping, nested groups, and empty group.
  {
    regex_t preg{};
    ASSERT_EQ(LIBC_NAMESPACE::regcomp(&preg, R"(a\(b\(c\)\)d)", 0), 0);
    scope_exit free_guard([&preg] { LIBC_NAMESPACE::regfree(&preg); });
    EXPECT_EQ(preg.re_nsub, size_t(2));
    regmatch_t pm[3] = {};
    ASSERT_EQ(LIBC_NAMESPACE::regexec(&preg, "xabcdy", 3, pm, 0), 0);
    EXPECT_EQ(pm[0].rm_so, regoff_t(1));
    EXPECT_EQ(pm[0].rm_eo, regoff_t(5));
    EXPECT_EQ(pm[1].rm_so, regoff_t(2));
    EXPECT_EQ(pm[1].rm_eo, regoff_t(4));
    EXPECT_EQ(pm[2].rm_so, regoff_t(3));
    EXPECT_EQ(pm[2].rm_eo, regoff_t(4));
  }

  // Empty \(\) is valid in BRE and captures a zero-length span.
  {
    regex_t preg{};
    ASSERT_EQ(LIBC_NAMESPACE::regcomp(&preg, R"(a\(\)b)", 0), 0);
    scope_exit free_guard([&preg] { LIBC_NAMESPACE::regfree(&preg); });
    EXPECT_EQ(preg.re_nsub, size_t(1));
    regmatch_t pm[2] = {};
    ASSERT_EQ(LIBC_NAMESPACE::regexec(&preg, "ab", 2, pm, 0), 0);
    EXPECT_EQ(pm[0].rm_so, regoff_t(0));
    EXPECT_EQ(pm[0].rm_eo, regoff_t(2));
    EXPECT_EQ(pm[1].rm_so, regoff_t(1));
    EXPECT_EQ(pm[1].rm_eo, regoff_t(1));
  }

  // Repeated BRE group with POSIX nullsubexpr capture.
  {
    regex_t preg{};
    ASSERT_EQ(LIBC_NAMESPACE::regcomp(&preg, R"(\(a*\)*\(x\))", 0), 0);
    scope_exit free_guard([&preg] { LIBC_NAMESPACE::regfree(&preg); });
    regmatch_t pm[3] = {};
    ASSERT_EQ(LIBC_NAMESPACE::regexec(&preg, "axa", 3, pm, 0), 0);
    EXPECT_EQ(pm[0].rm_so, regoff_t(0));
    EXPECT_EQ(pm[0].rm_eo, regoff_t(2));
    EXPECT_EQ(pm[1].rm_so, regoff_t(0));
    EXPECT_EQ(pm[1].rm_eo, regoff_t(1));
    EXPECT_EQ(pm[2].rm_so, regoff_t(1));
    EXPECT_EQ(pm[2].rm_eo, regoff_t(2));
  }

  // Unclosed \( and unmatched \) at depth 0 both return REG_EPAREN in BRE.
  const char *const bad_parens[] = {R"(a\()", R"(a\(b)", R"(a\))", R"(\))",
                                    R"(\(a\)\))"};
  for (const char *pat : bad_parens) {
    regex_t preg{};
    EXPECT_EQ(LIBC_NAMESPACE::regcomp(&preg, pat, 0), REG_EPAREN)
        << "pattern " << pat << "\n";
    LIBC_NAMESPACE::regfree(&preg);
  }
}

TEST(LlvmLibcRegexBreTest, ContextDependentAnchorsAndStar) {
  auto check = [](const char *pat, const char *str, int expected,
                  int cflags = 0) {
    regex_t preg{};
    ASSERT_EQ(LIBC_NAMESPACE::regcomp(&preg, pat, cflags | REG_NOSUB), 0)
        << "pattern " << pat << "\n";
    scope_exit free_guard([&preg] { LIBC_NAMESPACE::regfree(&preg); });
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, str, 0, nullptr, 0), expected)
        << "pattern " << pat << ", str " << str << "\n";
  };

  // '^' and '$' are literals outside branch-start / branch-end positions.
  check("a^b", "a^b", 0);
  check("a^b", "ab", REG_NOMATCH);
  check("a$b", "a$b", 0);
  check("a$b", "ab", REG_NOMATCH);
  check(R"(a\$)", "a$", 0);
  check(R"(a\$)", "a", REG_NOMATCH);
  check(R"(a\\$)", R"(a\)", 0);
  check(R"(a\\$)", R"(a\$)", REG_NOMATCH);

  // '^' right after '\(' and '$' right before '\)' act as anchors.
  check(R"(a*\(^b$\)c*)", "b", 0);
  check(R"(a*\(^b$\)c*)", "ab", REG_NOMATCH);
  check(R"(\($\)\(^\))", "", 0);
  check(R"(\($\)\(^\))", "a\n\nb", 0, REG_NEWLINE);

  // '*' is literal at branch start or directly after leading '^'.
  check("*a", "*a", 0);
  check("*a", "a", REG_NOMATCH);
  check("**a", "a", 0);
  check("**a", "***a", 0);
  check("^*", "*", 0);
  check("^*", "x*", REG_NOMATCH);
  check("^**$", "", 0);
  check("^**$", "***", 0);
  check(R"(a\(*\)b)", "a*b", 0);
  check(R"(a\(*\)b)", "ab", REG_NOMATCH);
  check(R"(a\(**\)b)", "ab", 0);
  check(R"(a\(**\)b)", "a***b", 0);
}

TEST(LlvmLibcRegexBreTest, BoundedRepetitionsAndBadRpt) {
  // Framed near-miss checks for \{n,m\}.
  {
    regex_t preg{};
    ASSERT_EQ(LIBC_NAMESPACE::regcomp(&preg, R"(xa\{2,3\}y)", REG_NOSUB), 0);
    scope_exit free_guard([&preg] { LIBC_NAMESPACE::regfree(&preg); });
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, "xaay", 0, nullptr, 0), 0);
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, "xaaay", 0, nullptr, 0), 0);
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, "xy", 0, nullptr, 0), REG_NOMATCH);
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, "xay", 0, nullptr, 0),
              REG_NOMATCH);
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, "xaaaay", 0, nullptr, 0),
              REG_NOMATCH);
  }

  // Zero-count and open-upper-bound intervals.
  {
    regex_t preg{};
    ASSERT_EQ(LIBC_NAMESPACE::regcomp(&preg, R"(ab\{0,0\}c)", REG_NOSUB), 0);
    scope_exit free_guard([&preg] { LIBC_NAMESPACE::regfree(&preg); });
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, "ac", 0, nullptr, 0), 0);
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, "abc", 0, nullptr, 0),
              REG_NOMATCH);
  }

  const char *const ebrace_pats[] = {R"(a\{1)", R"(a\{1a)", R"(a\{1,x)"};
  for (const char *pat : ebrace_pats) {
    regex_t preg{};
    EXPECT_EQ(LIBC_NAMESPACE::regcomp(&preg, pat, 0), REG_EBRACE);
    LIBC_NAMESPACE::regfree(&preg);
  }

  const char *const badbr_pats[] = {R"(a\{1a\})", R"(a\{,2\})", R"(a\{,\})",
                                    R"(a\{1,x\})", R"(a\{300\})",
                                    R"(a\{1,0\})"};
  for (const char *pat : badbr_pats) {
    regex_t preg{};
    EXPECT_EQ(LIBC_NAMESPACE::regcomp(&preg, pat, 0), REG_BADBR);
    LIBC_NAMESPACE::regfree(&preg);
  }

  const char *const badrpt_pats[] = {
      "a**",          "***a",           R"(a\(***\)b)", R"(\{)",
      R"(^\{1\})",    R"(\(\{1\}a\))",  R"(a\{1\}\{1\})", R"(a*\{1\})",
      R"(a\{1\}*)",   R"(a\+\+)",       R"(a\?\?)",     R"(a*\+)",
  };
  for (const char *pat : badrpt_pats) {
    regex_t preg{};
    EXPECT_EQ(LIBC_NAMESPACE::regcomp(&preg, pat, 0), REG_BADRPT)
        << "pattern " << pat << "\n";
    LIBC_NAMESPACE::regfree(&preg);
  }
}

TEST(LlvmLibcRegexBreTest, GnuExtensionsAndDeepNesting) {
  // GNU BRE extensions: \|, \+, \?.
  {
    regex_t preg{};
    ASSERT_EQ(
        LIBC_NAMESPACE::regcomp(&preg, R"(^\(cat\|dog\)\+s\?$)", REG_NOSUB), 0);
    scope_exit free_guard([&preg] { LIBC_NAMESPACE::regfree(&preg); });
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, "cat", 0, nullptr, 0), 0);
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, "dogs", 0, nullptr, 0), 0);
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, "catdogcats", 0, nullptr, 0), 0);
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, "", 0, nullptr, 0), REG_NOMATCH);
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, "catss", 0, nullptr, 0),
              REG_NOMATCH);
  }

  // Anchors next to \| in GNU BRE.
  {
    regex_t preg{};
    ASSERT_EQ(LIBC_NAMESPACE::regcomp(&preg, R"(^foo\|bar$)", REG_NOSUB), 0);
    scope_exit free_guard([&preg] { LIBC_NAMESPACE::regfree(&preg); });
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, "foox", 0, nullptr, 0), 0);
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, "xbar", 0, nullptr, 0), 0);
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, "xfoo", 0, nullptr, 0),
              REG_NOMATCH);
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, "barx", 0, nullptr, 0),
              REG_NOMATCH);
  }

  // Empty GNU BRE alternation branches are accepted as epsilon (matching
  // glibc).
  const char *const empty_alt[] = {R"(\|)",     R"(\|a)",     R"(a\|)",
                                   R"(a\|\|b)", R"(\(\|a\))", R"(\(a\|\))"};
  for (const char *pat : empty_alt) {
    regex_t preg{};
    ASSERT_EQ(LIBC_NAMESPACE::regcomp(&preg, pat, 0), 0);
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, "", 0, nullptr, 0), 0);
    LIBC_NAMESPACE::regfree(&preg);
  }

  // Iterative parser handles 128 nested BRE groups without recursion and
  // rejects 129 with REG_ESPACE.
  char deep_128[600];
  size_t pos = 0;
  for (size_t i = 0; i < 128; ++i) {
    deep_128[pos] = '\\';
    deep_128[pos + 1] = '(';
    pos += 2;
  }
  deep_128[pos] = 'x';
  ++pos;
  for (size_t i = 0; i < 128; ++i) {
    deep_128[pos] = '\\';
    deep_128[pos + 1] = ')';
    pos += 2;
  }
  deep_128[pos] = '\0';
  {
    regex_t preg{};
    ASSERT_EQ(LIBC_NAMESPACE::regcomp(&preg, deep_128, REG_NOSUB), 0);
    scope_exit free_guard([&preg] { LIBC_NAMESPACE::regfree(&preg); });
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, "x", 0, nullptr, 0), 0);
  }

  char deep_129[600];
  pos = 0;
  for (size_t i = 0; i < 129; ++i) {
    deep_129[pos] = '\\';
    deep_129[pos + 1] = '(';
    pos += 2;
  }
  deep_129[pos] = 'x';
  ++pos;
  for (size_t i = 0; i < 129; ++i) {
    deep_129[pos] = '\\';
    deep_129[pos + 1] = ')';
    pos += 2;
  }
  deep_129[pos] = '\0';
  {
    regex_t preg{};
    EXPECT_EQ(LIBC_NAMESPACE::regcomp(&preg, deep_129, REG_NOSUB), REG_ESPACE);
    LIBC_NAMESPACE::regfree(&preg);
  }
}
