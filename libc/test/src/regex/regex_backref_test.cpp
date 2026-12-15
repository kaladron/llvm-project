//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Unit tests for POSIX backreferences, superset prefiltering, and step budget.
///
//===----------------------------------------------------------------------===//

#include "hdr/regex_macros.h"
#include "hdr/types/regex_t.h"
#include "hdr/types/regmatch_t.h"
#include "hdr/types/regoff_t.h"
#include "src/__support/CPP/scope.h"
#include "src/regex/regcomp.h"
#include "src/regex/regexec.h"
#include "src/regex/regfree.h"
#include "test/UnitTest/Test.h"

using LIBC_NAMESPACE::cpp::scope_exit;

TEST(LlvmLibcRegexBackrefTest, BasicAndNearMissExactMatch) {
  // Verify exact byte-for-byte matching (not just superset prefilter match).
  {
    regex_t preg{};
    ASSERT_EQ(LIBC_NAMESPACE::regcomp(&preg, R"(^\([a-z][0-9]\)\1$)", 0), 0);
    scope_exit free_guard([&preg] { LIBC_NAMESPACE::regfree(&preg); });
    regmatch_t pm[2] = {};
    ASSERT_EQ(LIBC_NAMESPACE::regexec(&preg, "a1a1", 2, pm, 0), 0);
    EXPECT_EQ(pm[0].rm_so, regoff_t(0));
    EXPECT_EQ(pm[0].rm_eo, regoff_t(4));
    EXPECT_EQ(pm[1].rm_so, regoff_t(0));
    EXPECT_EQ(pm[1].rm_eo, regoff_t(2));
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, "a1a2", 2, pm, 0), REG_NOMATCH);
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, "a1b1", 2, pm, 0), REG_NOMATCH);
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, "a1a1a1", 2, pm, 0), REG_NOMATCH);
  }

  // Odd-vs-even length rejection and REG_NOSUB correctness.
  {
    regex_t preg{};
    ASSERT_EQ(LIBC_NAMESPACE::regcomp(&preg, R"(^\(a\+\)\1$)", REG_NOSUB), 0);
    scope_exit free_guard([&preg] { LIBC_NAMESPACE::regfree(&preg); });
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, "aa", 0, nullptr, 0), 0);
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, "aaaa", 0, nullptr, 0), 0);
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, "a", 0, nullptr, 0), REG_NOMATCH);
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, "aaa", 0, nullptr, 0),
              REG_NOMATCH);
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, "aaaaa", 0, nullptr, 0),
              REG_NOMATCH);
  }

  // ERE multiple, nested, and case-insensitive backreferences.
  {
    regex_t preg{};
    ASSERT_EQ(LIBC_NAMESPACE::regcomp(&preg, R"((a)(b)\2\1)", REG_EXTENDED), 0);
    scope_exit free_guard([&preg] { LIBC_NAMESPACE::regfree(&preg); });
    regmatch_t pm[3] = {};
    ASSERT_EQ(LIBC_NAMESPACE::regexec(&preg, "xxabbayy", 3, pm, 0), 0);
    EXPECT_EQ(pm[0].rm_so, regoff_t(2));
    EXPECT_EQ(pm[0].rm_eo, regoff_t(6));
    EXPECT_EQ(pm[1].rm_so, regoff_t(2));
    EXPECT_EQ(pm[1].rm_eo, regoff_t(3));
    EXPECT_EQ(pm[2].rm_so, regoff_t(3));
    EXPECT_EQ(pm[2].rm_eo, regoff_t(4));
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, "abaa", 3, pm, 0), REG_NOMATCH);
  }

  {
    regex_t preg{};
    ASSERT_EQ(LIBC_NAMESPACE::regcomp(&preg, R"(^([a-z]+)-\1$)",
                                      REG_EXTENDED | REG_ICASE),
              0);
    scope_exit free_guard([&preg] { LIBC_NAMESPACE::regfree(&preg); });
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, "Foo-fOO", 0, nullptr, 0), 0);
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, "Foo-bar", 0, nullptr, 0),
              REG_NOMATCH);
  }
}

TEST(LlvmLibcRegexBackrefTest, UncapturedEmptyAndPosixLeftmostLongest) {
  // Uncaptured group fails backreference; empty-captured group matches empty.
  {
    regex_t preg{};
    ASSERT_EQ(LIBC_NAMESPACE::regcomp(&preg, R"((a)|\1)", REG_EXTENDED), 0);
    scope_exit free_guard([&preg] { LIBC_NAMESPACE::regfree(&preg); });
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, "b", 0, nullptr, 0), REG_NOMATCH);
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, "a", 0, nullptr, 0), 0);
  }
  {
    regex_t preg{};
    ASSERT_EQ(LIBC_NAMESPACE::regcomp(&preg, R"(^(a?)\1$)", REG_EXTENDED), 0);
    scope_exit free_guard([&preg] { LIBC_NAMESPACE::regfree(&preg); });
    regmatch_t pm[2] = {};
    ASSERT_EQ(LIBC_NAMESPACE::regexec(&preg, "", 2, pm, 0), 0);
    EXPECT_EQ(pm[0].rm_so, regoff_t(0));
    EXPECT_EQ(pm[0].rm_eo, regoff_t(0));
    EXPECT_EQ(pm[1].rm_so, regoff_t(0));
    EXPECT_EQ(pm[1].rm_eo, regoff_t(0));
  }

  // Spencer leftmost-longest backref classic: \(ab*\)[ab]*\1 on "ababaaa".
  {
    regex_t preg{};
    ASSERT_EQ(LIBC_NAMESPACE::regcomp(&preg, R"(\(ab*\)[ab]*\1)", 0), 0);
    scope_exit free_guard([&preg] { LIBC_NAMESPACE::regfree(&preg); });
    regmatch_t pm[2] = {};
    ASSERT_EQ(LIBC_NAMESPACE::regexec(&preg, "ababaaa", 2, pm, 0), 0);
    EXPECT_EQ(pm[0].rm_so, regoff_t(0));
    EXPECT_EQ(pm[0].rm_eo, regoff_t(7));
    EXPECT_EQ(pm[1].rm_so, regoff_t(0));
    EXPECT_EQ(pm[1].rm_eo, regoff_t(1));
  }

  // AT&T nullsubexpr.dat backref cases: trailing empty iteration needed for \1.
  {
    regex_t preg{};
    ASSERT_EQ(LIBC_NAMESPACE::regcomp(&preg, R"(\(a*\)*\(x\)\(\1\))", 0), 0);
    scope_exit free_guard([&preg] { LIBC_NAMESPACE::regfree(&preg); });
    regmatch_t pm[4] = {};
    ASSERT_EQ(LIBC_NAMESPACE::regexec(&preg, "ax", 4, pm, 0), 0);
    EXPECT_EQ(pm[0].rm_so, regoff_t(0));
    EXPECT_EQ(pm[0].rm_eo, regoff_t(2));
    EXPECT_EQ(pm[1].rm_so, regoff_t(1));
    EXPECT_EQ(pm[1].rm_eo, regoff_t(1));
    EXPECT_EQ(pm[2].rm_so, regoff_t(1));
    EXPECT_EQ(pm[2].rm_eo, regoff_t(2));
    EXPECT_EQ(pm[3].rm_so, regoff_t(2));
    EXPECT_EQ(pm[3].rm_eo, regoff_t(2));

    ASSERT_EQ(LIBC_NAMESPACE::regexec(&preg, "axa", 4, pm, 0), 0);
    EXPECT_EQ(pm[0].rm_so, regoff_t(0));
    EXPECT_EQ(pm[0].rm_eo, regoff_t(3));
    EXPECT_EQ(pm[1].rm_so, regoff_t(0));
    EXPECT_EQ(pm[1].rm_eo, regoff_t(1));
    EXPECT_EQ(pm[2].rm_so, regoff_t(1));
    EXPECT_EQ(pm[2].rm_eo, regoff_t(2));
    EXPECT_EQ(pm[3].rm_so, regoff_t(2));
    EXPECT_EQ(pm[3].rm_eo, regoff_t(3));
  }

  // Zero-quantified backreference elimination ({0} / {0,0}).
  {
    regex_t preg{};
    ASSERT_EQ(
        LIBC_NAMESPACE::regcomp(&preg, R"(a(.*)b(\1){0}c)", REG_EXTENDED), 0);
    scope_exit free_guard([&preg] { LIBC_NAMESPACE::regfree(&preg); });
    regmatch_t pm[3] = {};
    ASSERT_EQ(LIBC_NAMESPACE::regexec(&preg, "aXYZbc", 3, pm, 0), 0);
    EXPECT_EQ(pm[0].rm_so, regoff_t(0));
    EXPECT_EQ(pm[0].rm_eo, regoff_t(6));
    EXPECT_EQ(pm[1].rm_so, regoff_t(1));
    EXPECT_EQ(pm[1].rm_eo, regoff_t(4));
    EXPECT_EQ(pm[2].rm_so, regoff_t(-1));
    EXPECT_EQ(pm[2].rm_eo, regoff_t(-1));
  }
}

TEST(LlvmLibcRegexBackrefTest, ErrorsAndStepBudgetCanary) {
  // Referencing non-existent or still-open groups returns REG_ESUBREG.
  const char *const bad_refs[] = {R"(\1)", R"(a\(b\)\2c)", R"(a\(b\1\)c)",
                                  R"(a(\1){0})"};
  for (const char *pat : bad_refs) {
    regex_t preg{};
    const int flags = pat[0] == 'a' && pat[1] == '(' ? REG_EXTENDED : 0;
    EXPECT_EQ(LIBC_NAMESPACE::regcomp(&preg, pat, flags), REG_ESUBREG)
        << "pattern " << pat << "\n";
    LIBC_NAMESPACE::regfree(&preg);
  }

  // Pathological ReDoS backreference pattern must terminate cleanly via the
  // step budget (REG_ESPACE) rather than hanging.
  {
    regex_t preg{};
    ASSERT_EQ(LIBC_NAMESPACE::regcomp(&preg, R"(^((a+)+)\1b$)", REG_EXTENDED),
              0);
    scope_exit free_guard([&preg] { LIBC_NAMESPACE::regfree(&preg); });
    // 29 'a's (odd) + 'b': the superset prefilter matches, entering the
    // backtracker which cannot split 29 'a's into two equal halves and hits
    // the step budget cleanly without touching caller pmatch.
    regmatch_t pm[2] = {{42, 99}, {42, 99}};
    const int rc = LIBC_NAMESPACE::regexec(
        &preg, "aaaaaaaaaaaaaaaaaaaaaaaaaaaaab", 2, pm, 0);
    EXPECT_EQ(rc, REG_ESPACE);
    EXPECT_EQ(pm[0].rm_so, regoff_t(42));
    EXPECT_EQ(pm[0].rm_eo, regoff_t(99));
  }
}

TEST(LlvmLibcRegexBackrefTest, PosixDisambiguationAndFlagEdges) {
  auto check = [](const char *pat, const char *input, size_t nmatch,
                  const regmatch_t *expected) {
    regex_t preg{};
    ASSERT_EQ(LIBC_NAMESPACE::regcomp(&preg, pat, REG_EXTENDED), 0)
        << "pattern " << pat << "\n";
    scope_exit free_guard([&preg] { LIBC_NAMESPACE::regfree(&preg); });
    regmatch_t pm[8];
    for (size_t i = 0; i < 8; ++i)
      pm[i] = {-99, -99};
    ASSERT_EQ(LIBC_NAMESPACE::regexec(&preg, input, nmatch, pm, 0), 0)
        << "pattern " << pat << ", input " << input << "\n";
    for (size_t i = 0; i < nmatch; ++i) {
      EXPECT_EQ(pm[i].rm_so, expected[i].rm_so)
          << "pattern " << pat << ", slot " << i << "\n";
      EXPECT_EQ(pm[i].rm_eo, expected[i].rm_eo)
          << "pattern " << pat << ", slot " << i << "\n";
    }
  };

  // Full POSIX Okui-Suzuki disambiguation inside backreference patterns.
  const regmatch_t exp_rep3[5] = {
      {0, 6}, {3, 4}, {-1, -1}, {3, 4}, {4, 5}};
  check(R"(((..)|(.)){3}(z)\4)", "aaaazz", 5, exp_rep3);

  const regmatch_t exp_rep2_null[4] = {{0, 4}, {1, 1}, {1, 2}, {2, 3}};
  check(R"((a*){2}(x)(z)\3)", "axzz", 4, exp_rep2_null);

  const regmatch_t exp_greedy_rep[2] = {{0, 4}, {2, 3}};
  check(R"(^(a|aa)+\1$)", "aaaa", 2, exp_greedy_rep);

  const regmatch_t exp_alt_unnamed[4] = {{0, 4}, {0, 2}, {-1, -1}, {2, 3}};
  check(R"((a*b|(a)b)(z)\3)", "abzz", 4, exp_alt_unnamed);

  const regmatch_t exp_leftassoc[5] = {{0, 6}, {0, 1}, {1, 4}, {4, 4}, {4, 5}};
  check(R"((a|ab)(c|bcd)(d*)(z)\4)", "abcdzz", 5, exp_leftassoc);

  // Backreference \9 with 9 groups.
  {
    regex_t preg{};
    ASSERT_EQ(LIBC_NAMESPACE::regcomp(
                  &preg, R"((a)(b)(c)(d)(e)(f)(g)(h)(i)\9)", REG_EXTENDED),
              0);
    scope_exit free_guard([&preg] { LIBC_NAMESPACE::regfree(&preg); });
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, "abcdefghii", 0, nullptr, 0), 0);
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, "abcdefghij", 0, nullptr, 0),
              REG_NOMATCH);
  }

  // REG_STARTEND with non-zero base_offset and embedded NUL byte.
  {
    regex_t preg{};
    ASSERT_EQ(LIBC_NAMESPACE::regcomp(&preg, R"((a.b)\1)", REG_EXTENDED), 0);
    scope_exit free_guard([&preg] { LIBC_NAMESPACE::regfree(&preg); });
    const char buf[] = {'x', 'x', 'a', '\0', 'b', 'a', '\0', 'b', 'y'};
    regmatch_t pm[2] = {{2, 8}, {-9, -9}};
    ASSERT_EQ(LIBC_NAMESPACE::regexec(&preg, buf, 2, pm, REG_STARTEND), 0);
    EXPECT_EQ(pm[0].rm_so, regoff_t(2));
    EXPECT_EQ(pm[0].rm_eo, regoff_t(8));
    EXPECT_EQ(pm[1].rm_so, regoff_t(2));
    EXPECT_EQ(pm[1].rm_eo, regoff_t(5));
  }

  // REG_NEWLINE with backreferenced newline and multiline ^ / $.
  {
    regex_t preg{};
    ASSERT_EQ(LIBC_NAMESPACE::regcomp(&preg, "^(\n)\\1$",
                                      REG_EXTENDED | REG_NEWLINE),
              0);
    scope_exit free_guard([&preg] { LIBC_NAMESPACE::regfree(&preg); });
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, "x\n\n\n\ny", 0, nullptr, 0), 0);
  }

  // Anchored ^ backreference pattern stops at start == 0 without burning step
  // budget on long non-matching inputs.
  {
    regex_t preg{};
    ASSERT_EQ(LIBC_NAMESPACE::regcomp(&preg, R"(^(a)\1$)", REG_EXTENDED), 0);
    scope_exit free_guard([&preg] { LIBC_NAMESPACE::regfree(&preg); });
    char long_in[256];
    long_in[0] = 'a';
    for (size_t i = 1; i < 255; ++i)
      long_in[i] = 'b';
    long_in[255] = '\0';
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, long_in, 0, nullptr, 0),
              REG_NOMATCH);
  }
}

TEST(LlvmLibcRegexBackrefTest, RegNosubBracketSubElementBackrefs) {
  struct Case {
    const char *pat;
    int cflags;
    const char *match_in;
    const char *nomatch_in;
  };
  const Case cases[] = {
      // POSIX bracket sub-elements ([:...:], [=...=], [....]) followed by
      // literal '[' before ']' or '^]' must not misalign bracket tracking in
      // regcomp's REG_NOSUB backreference prescan.
      {R"((a)[[:alpha:][]\1)", REG_EXTENDED | REG_NOSUB, "a[a", "ab"},
      {R"((a)[[:alpha:][]\1)", REG_EXTENDED | REG_NOSUB, "aba", "a[b"},
      {R"(\(a\)[[:alpha:][]\1)", REG_NOSUB, "a[a", "ab"},
      {R"((a)[[:alpha:][^]\1)", REG_EXTENDED | REG_NOSUB, "a^a", "ab"},
      {R"((a)[[=a=][]\1)", REG_EXTENDED | REG_NOSUB, "a[a", "a[b"},
      {R"((a)[[.a.][]\1)", REG_EXTENDED | REG_NOSUB, "aaa", "aab"},
      {R"((a)[[.].][]\1)", REG_EXTENDED | REG_NOSUB, "a]a", "a]b"},
      // Leading '^' only preserves the first-position ']' rule once; a second
      // '^' is a literal element so the following ']' closes the bracket.
      {R"((a)[^^]\1)", REG_EXTENDED | REG_NOSUB, "aba", "ab"},
      {R"((a)[^^]\1)", REG_EXTENDED | REG_NOSUB, "aba", "a^a"},
      // First-position ']' inside normal and negated brackets.
      {R"((a)[]]\1)", REG_EXTENDED | REG_NOSUB, "a]a", "a]b"},
      {R"((a)[^]]\1)", REG_EXTENDED | REG_NOSUB, "aba", "a]a"},
      // Word-boundary bracket extension [[:<:]] before a backreference.
      {R"((a) [[:<:]]\1)", REG_EXTENDED | REG_NOSUB, "a a", "a b"},
      // Literal \1 inside a bracket expression or after '\\' is not a backref.
      {R"((a)[\1])", REG_EXTENDED | REG_NOSUB, "a1", "ab"},
      {R"((a)\\1)", REG_EXTENDED | REG_NOSUB, R"(a\1)", "aa"},
  };

  for (const Case &c : cases) {
    regex_t preg{};
    ASSERT_EQ(LIBC_NAMESPACE::regcomp(&preg, c.pat, c.cflags), 0)
        << "pattern " << c.pat << "\n";
    scope_exit free_guard([&preg] { LIBC_NAMESPACE::regfree(&preg); });
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, c.match_in, 0, nullptr, 0), 0)
        << "pattern " << c.pat << ", input " << c.match_in << "\n";
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, c.nomatch_in, 0, nullptr, 0),
              REG_NOMATCH)
        << "pattern " << c.pat << ", input " << c.nomatch_in << "\n";
  }
}

TEST(LlvmLibcRegexBackrefTest, LongLineFrameCapAndLongPrefixSkip) {
  // ^\(.*\)\1$ on a 2048-byte doubled line must not hit MAX_FRAMES
  // (REG_ESPACE).
  {
    regex_t preg{};
    ASSERT_EQ(LIBC_NAMESPACE::regcomp(&preg, R"(^\(.*\)\1$)", 0), 0);
    scope_exit free_guard([&preg] { LIBC_NAMESPACE::regfree(&preg); });
    static char line[2049];
    for (size_t i = 0; i < 1024; ++i) {
      const char ch = static_cast<char>('a' + (i % 26));
      line[i] = ch;
      line[i + 1024] = ch;
    }
    line[2048] = '\0';
    regmatch_t pm[2] = {};
    ASSERT_EQ(LIBC_NAMESPACE::regexec(&preg, line, 2, pm, 0), 0);
    EXPECT_EQ(pm[0].rm_so, regoff_t(0));
    EXPECT_EQ(pm[0].rm_eo, regoff_t(2048));
    EXPECT_EQ(pm[1].rm_so, regoff_t(0));
    EXPECT_EQ(pm[1].rm_eo, regoff_t(1024));
  }

  // \(a\)\1 after 50,000 non-matching 'b' bytes skips impossible starts in O(1)
  // without exhausting LIBC_CONF_REGEX_BACKTRACK_LIMIT.
  {
    regex_t preg{};
    ASSERT_EQ(LIBC_NAMESPACE::regcomp(&preg, R"(\(a\)\1)", 0), 0);
    scope_exit free_guard([&preg] { LIBC_NAMESPACE::regfree(&preg); });
    static char long_prefix[50003];
    for (size_t i = 0; i < 50000; ++i)
      long_prefix[i] = 'b';
    long_prefix[50000] = 'a';
    long_prefix[50001] = 'a';
    long_prefix[50002] = '\0';
    regmatch_t pm[2] = {};
    ASSERT_EQ(LIBC_NAMESPACE::regexec(&preg, long_prefix, 2, pm, 0), 0);
    EXPECT_EQ(pm[0].rm_so, regoff_t(50000));
    EXPECT_EQ(pm[0].rm_eo, regoff_t(50002));
    EXPECT_EQ(pm[1].rm_so, regoff_t(50000));
    EXPECT_EQ(pm[1].rm_eo, regoff_t(50001));
  }
}

TEST(LlvmLibcRegexBackrefTest, BackrefRepeatExpansionLimits) {
  auto expect_compile_err = [](const char *pat, int cflags, int expected_err) {
    regex_t preg{};
    EXPECT_EQ(LIBC_NAMESPACE::regcomp(&preg, pat, cflags), expected_err)
        << "pattern " << pat << "\n";
    LIBC_NAMESPACE::regfree(&preg);
  };

  // Nested bounded quantifiers over backreferences must enforce
  // MAX_REPEAT_EXPANSION (32,768) uniformly in ERE, BRE, and REG_NOSUB.
  expect_compile_err(R"(()((\1){255}){200})", REG_EXTENDED, REG_ESPACE);
  expect_compile_err(R"(()((\1){200}){200})", REG_EXTENDED | REG_NOSUB,
                     REG_ESPACE);
  expect_compile_err(R"(\(\)\(\(\1\)\{255\}\)\{200\})", 0, REG_ESPACE);
  expect_compile_err(R"(\(\)\(\(\1\)\{200\}\)\{200\})", REG_NOSUB, REG_ESPACE);
  expect_compile_err(R"(()((\1){182}){181})", REG_EXTENDED, REG_ESPACE);
  expect_compile_err(R"(()(((\1){1,255})*){200})", REG_EXTENDED, REG_ESPACE);
  expect_compile_err(R"(()(((\1){255})+){200})", REG_EXTENDED, REG_ESPACE);
  expect_compile_err(R"(()(((\1){255})?){200})", REG_EXTENDED, REG_ESPACE);

  // Exact MAX_REPEAT_EXPANSION boundary (181 * 181 = 32,761 <= 32,768)
  // compiles cleanly (kept compile-only here so the hermetic 1 MiB non-freeing
  // bump heap preserves headroom for subsequent test cases; full-scale regexec
  // coverage lives in hosted regexec_fuzz_test), while smaller nested repeats,
  // (R{m,n})*, and {0} elimination compile and match.
  {
    regex_t preg{};
    ASSERT_EQ(
        LIBC_NAMESPACE::regcomp(&preg, R"(()((\1){181}){181})", REG_EXTENDED),
        0);
    LIBC_NAMESPACE::regfree(&preg);
  }
  {
    regex_t preg{};
    ASSERT_EQ(
        LIBC_NAMESPACE::regcomp(&preg, R"(()((\1){10}){10})", REG_EXTENDED), 0);
    scope_exit free_guard([&preg] { LIBC_NAMESPACE::regfree(&preg); });
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, "", 0, nullptr, 0), 0);
  }
  {
    regex_t preg{};
    ASSERT_EQ(LIBC_NAMESPACE::regcomp(&preg, R"(()((\1){255})*)", REG_EXTENDED),
              0);
    scope_exit free_guard([&preg] { LIBC_NAMESPACE::regfree(&preg); });
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, "", 0, nullptr, 0), 0);
  }
  {
    regex_t preg{};
    ASSERT_EQ(LIBC_NAMESPACE::regcomp(&preg, R"(a(.*)(((\1){0}){255}){255}c)",
                                      REG_EXTENDED),
              0);
    scope_exit free_guard([&preg] { LIBC_NAMESPACE::regfree(&preg); });
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, "aXYZc", 0, nullptr, 0), 0);
  }
}
