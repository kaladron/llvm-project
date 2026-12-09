//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Submatch and pmatch contract tests for POSIX regexec.
///
//===----------------------------------------------------------------------===//

#include "hdr/regex_macros.h"
#include "hdr/types/regex_t.h"
#include "hdr/types/regmatch_t.h"
#include "hdr/types/regoff_t.h"
#include "hdr/types/size_t.h"
#include "src/__support/CPP/scope.h"
#include "src/__support/CPP/string_view.h"
#include "src/__support/regex/regex_expr_pool.h"
#include "src/__support/regex/regex_parser.h"
#include "src/regex/regcomp.h"
#include "src/regex/regexec.h"
#include "src/regex/regfree.h"
#include "test/UnitTest/Test.h"

using LIBC_NAMESPACE::cpp::scope_exit;

namespace {

// Compiles pattern, matches it against input, and expects pmatch[0] to be
// [expected_so, expected_eo).  A failure names the pattern and the input.
void expect_span(const char *pattern, const char *input, regoff_t expected_so,
                 regoff_t expected_eo, int cflags = REG_EXTENDED,
                 int eflags = 0) {
  regex_t preg{};
  ASSERT_EQ(LIBC_NAMESPACE::regcomp(&preg, pattern, cflags), 0)
      << "pattern " << pattern << "\n";
  scope_exit free_guard([&preg] { LIBC_NAMESPACE::regfree(&preg); });

  regmatch_t pm[1] = {{-9, -9}};
  ASSERT_EQ(LIBC_NAMESPACE::regexec(&preg, input, 1, pm, eflags), 0)
      << "pattern " << pattern << ", input " << input << "\n";
  EXPECT_EQ(pm[0].rm_so, expected_so)
      << "pattern " << pattern << ", input " << input << "\n";
  EXPECT_EQ(pm[0].rm_eo, expected_eo)
      << "pattern " << pattern << ", input " << input << "\n";
}

} // namespace

TEST(LlvmLibcRegexSubmatchTest, WholeMatchSpanAndPmatchContract) {
  regex_t preg{};
  ASSERT_EQ(LIBC_NAMESPACE::regcomp(&preg, "hello", REG_EXTENDED), 0);
  scope_exit free_guard([&preg] { LIBC_NAMESPACE::regfree(&preg); });

  regmatch_t pm[2] = {{42, 99}, {77, 88}};
  EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, "goodbye", 2, pm, 0), REG_NOMATCH);
  EXPECT_EQ(pm[0].rm_so, regoff_t(42));
  EXPECT_EQ(pm[0].rm_eo, regoff_t(99));
  EXPECT_EQ(pm[1].rm_so, regoff_t(77));
  EXPECT_EQ(pm[1].rm_eo, regoff_t(88));

  EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, "say hello", 2, pm, 0), 0);
  EXPECT_EQ(pm[0].rm_so, regoff_t(4));
  EXPECT_EQ(pm[0].rm_eo, regoff_t(9));
  EXPECT_EQ(pm[1].rm_so, regoff_t(-1));
  EXPECT_EQ(pm[1].rm_eo, regoff_t(-1));

  // nmatch == 0 allows pmatch == nullptr even without REG_NOSUB.
  EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, "say hello", 0, nullptr, 0), 0);

  // REG_NOSUB ignores nmatch and pmatch: nullptr succeeds and non-null pmatch
  // is left untouched on match.
  regex_t nosub{};
  ASSERT_EQ(LIBC_NAMESPACE::regcomp(&nosub, "hello", REG_EXTENDED | REG_NOSUB),
            0);
  scope_exit free_nosub([&nosub] { LIBC_NAMESPACE::regfree(&nosub); });
  EXPECT_EQ(LIBC_NAMESPACE::regexec(&nosub, "say hello", 2, nullptr, 0), 0);
  regmatch_t untouched[1] = {{11, 22}};
  EXPECT_EQ(LIBC_NAMESPACE::regexec(&nosub, "say hello", 1, untouched, 0), 0);
  EXPECT_EQ(untouched[0].rm_so, regoff_t(11));
  EXPECT_EQ(untouched[0].rm_eo, regoff_t(22));
}

TEST(LlvmLibcRegexSubmatchTest, LeftmostLongestCases) {
  expect_span("a", "aXa", 0, 1);
  expect_span("foo", "foo foo", 0, 3);
  expect_span("a|bcd", "abcd", 0, 1);
  expect_span("abcde|bcd", "abcde", 0, 5);
  expect_span("ab|bcde", "abcde", 0, 2);
  expect_span("a|b.*", "abz", 0, 1);
  expect_span("a*", "bbb", 0, 0);
  expect_span("a|ab", "ab", 0, 2);
  expect_span("b+", "abbbc", 1, 4);
  expect_span("foo", "hello foo world", 6, 9);

  // Near-miss non-match leaves caller-provided pmatch untouched.
  regex_t preg{};
  ASSERT_EQ(LIBC_NAMESPACE::regcomp(&preg, "b+d", REG_EXTENDED), 0);
  scope_exit free_guard([&preg] { LIBC_NAMESPACE::regfree(&preg); });
  regmatch_t pm[1] = {{5, 7}};
  EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, "abbbc", 1, pm, 0), REG_NOMATCH);
  EXPECT_EQ(pm[0].rm_so, regoff_t(5));
  EXPECT_EQ(pm[0].rm_eo, regoff_t(7));
}

TEST(LlvmLibcRegexSubmatchTest, NullableUnanchoredSpans) {
  // Leftmost start always wins; among matches at that start, longest end wins.
  expect_span("a*", "aa", 0, 2);
  expect_span("a?", "aa", 0, 1);
  expect_span("a*", "baa", 0, 0);
  expect_span("a+", "baa", 1, 3);
  expect_span("", "abc", 0, 0);
  expect_span("^|abc", "abc", 0, 3);
}

TEST(LlvmLibcRegexSubmatchTest, AnchorsNewlineAndEflags) {
  expect_span("^", "abc", 0, 0);
  expect_span("$", "a", 1, 1);
  expect_span("$", "abc", 3, 3);
  expect_span("^$", "", 0, 0);
  expect_span("^abc$", "abc", 0, 3);
  expect_span("^b$", "a\nb\nc", 2, 3, REG_EXTENDED | REG_NEWLINE, 0);
  expect_span("^a", "x\na", 2, 3, REG_EXTENDED | REG_NEWLINE, REG_NOTBOL);
  expect_span("a.*", "xab\nc", 1, 5, REG_EXTENDED, 0);
  expect_span("a.*", "xab\nc", 1, 3, REG_EXTENDED | REG_NEWLINE, 0);
  // With REG_NOTBOL the zero-width '^' first matches at offset 2, after the
  // newline, while the match that started at 'a' is still running and ends
  // at 3.
  expect_span("a([a-z]|\n)*z|^", "a\nz", 0, 3, REG_EXTENDED | REG_NEWLINE,
              REG_NOTBOL);
  // The single 'a' ends first, at offset 2, while the match that started at
  // offset 0 still needs '$' to hold at offset 3.
  expect_span("xab$|a", "xab", 0, 3);
  // The same, with '$' needed at offset 2, exactly where the 'a' ends.
  expect_span("xa$\nb|a", "xa\nb", 0, 4, REG_EXTENDED | REG_NEWLINE, 0);

  regex_t bol_a{};
  ASSERT_EQ(LIBC_NAMESPACE::regcomp(&bol_a, "^a", REG_EXTENDED), 0);
  scope_exit free_bol([&bol_a] { LIBC_NAMESPACE::regfree(&bol_a); });
  regmatch_t pm[1] = {{3, 4}};
  EXPECT_EQ(LIBC_NAMESPACE::regexec(&bol_a, "a", 1, pm, REG_NOTBOL),
            REG_NOMATCH);
  EXPECT_EQ(pm[0].rm_so, regoff_t(3));
  EXPECT_EQ(pm[0].rm_eo, regoff_t(4));

  regex_t eol_b{};
  ASSERT_EQ(LIBC_NAMESPACE::regcomp(&eol_b, "b$", REG_EXTENDED), 0);
  scope_exit free_eol([&eol_b] { LIBC_NAMESPACE::regfree(&eol_b); });
  EXPECT_EQ(LIBC_NAMESPACE::regexec(&eol_b, "ab", 1, pm, REG_NOTEOL),
            REG_NOMATCH);
}

TEST(LlvmLibcRegexSubmatchTest, SubgroupCaptureAndRepeatedGuard) {
  // ExprPool must remain 100% group-free: a(((b)))c has identical pool size
  // to abc.
  {
    LIBC_NAMESPACE::regex::ExprPool grouped_pool;
    LIBC_NAMESPACE::regex::ExprPool plain_pool;
    auto g = LIBC_NAMESPACE::regex::parse_ere(
        LIBC_NAMESPACE::cpp::string_view("a(((b)))c"), REG_EXTENDED,
        grouped_pool);
    auto p = LIBC_NAMESPACE::regex::parse_ere(
        LIBC_NAMESPACE::cpp::string_view("abc"), REG_EXTENDED, plain_pool);
    ASSERT_TRUE(g.has_value());
    ASSERT_TRUE(p.has_value());
    EXPECT_EQ(grouped_pool.size(), plain_pool.size());
  }

  // Non-repeating subgroup capture populates pmatch[1..k] cleanly.
  {
    regex_t grouped{};
    ASSERT_EQ(LIBC_NAMESPACE::regcomp(&grouped, "key=([a-z]+)", REG_EXTENDED),
              0);
    scope_exit free_grouped([&grouped] { LIBC_NAMESPACE::regfree(&grouped); });
    ASSERT_EQ(grouped.re_nsub, size_t(1));

    regmatch_t pm2[2] = {{10, 20}, {30, 40}};
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&grouped, "nomatch", 2, pm2, 0),
              REG_NOMATCH);
    EXPECT_EQ(pm2[0].rm_so, regoff_t(10));
    EXPECT_EQ(pm2[1].rm_so, regoff_t(30));

    ASSERT_EQ(LIBC_NAMESPACE::regexec(&grouped, "x key=abc y", 2, pm2, 0), 0);
    EXPECT_EQ(pm2[0].rm_so, regoff_t(2));
    EXPECT_EQ(pm2[0].rm_eo, regoff_t(9));
    EXPECT_EQ(pm2[1].rm_so, regoff_t(6));
    EXPECT_EQ(pm2[1].rm_eo, regoff_t(9));
  }

  // Fixed-offset tag deduction (date pattern), adjacent groups, and nested
  // groups.
  {
    regex_t date{};
    ASSERT_EQ(LIBC_NAMESPACE::regcomp(
                  &date, "^([0-9]{4})-([0-9]{2})-([0-9]{2})$", REG_EXTENDED),
              0);
    scope_exit free_date([&date] { LIBC_NAMESPACE::regfree(&date); });
    regmatch_t pm[4] = {};
    ASSERT_EQ(LIBC_NAMESPACE::regexec(&date, "2026-12-09", 4, pm, 0), 0);
    EXPECT_EQ(pm[0].rm_so, regoff_t(0));
    EXPECT_EQ(pm[0].rm_eo, regoff_t(10));
    EXPECT_EQ(pm[1].rm_so, regoff_t(0));
    EXPECT_EQ(pm[1].rm_eo, regoff_t(4));
    EXPECT_EQ(pm[2].rm_so, regoff_t(5));
    EXPECT_EQ(pm[2].rm_eo, regoff_t(7));
    EXPECT_EQ(pm[3].rm_so, regoff_t(8));
    EXPECT_EQ(pm[3].rm_eo, regoff_t(10));

    // Passing nmatch < re_nsub + 1 fills only requested slots without touching
    // higher caller slots.
    regmatch_t small_pm[3] = {{99, 99}, {99, 99}, {77, 88}};
    ASSERT_EQ(LIBC_NAMESPACE::regexec(&date, "2026-12-09", 2, small_pm, 0), 0);
    EXPECT_EQ(small_pm[1].rm_so, regoff_t(0));
    EXPECT_EQ(small_pm[1].rm_eo, regoff_t(4));
    EXPECT_EQ(small_pm[2].rm_so, regoff_t(77));
    EXPECT_EQ(small_pm[2].rm_eo, regoff_t(88));
  }

  // Nested groups and non-participating alternation branches reset pre-filled
  // pmatch slots to {-1, -1}.
  {
    regex_t nested{};
    ASSERT_EQ(LIBC_NAMESPACE::regcomp(&nested, "(a(b))", REG_EXTENDED), 0);
    scope_exit free_nested([&nested] { LIBC_NAMESPACE::regfree(&nested); });
    regmatch_t pm[3] = {};
    ASSERT_EQ(LIBC_NAMESPACE::regexec(&nested, "ab", 3, pm, 0), 0);
    EXPECT_EQ(pm[1].rm_so, regoff_t(0));
    EXPECT_EQ(pm[1].rm_eo, regoff_t(2));
    EXPECT_EQ(pm[2].rm_so, regoff_t(1));
    EXPECT_EQ(pm[2].rm_eo, regoff_t(2));

    regex_t alt_re{};
    ASSERT_EQ(LIBC_NAMESPACE::regcomp(&alt_re, "a(b)|c(d)", REG_EXTENDED), 0);
    scope_exit free_alt([&alt_re] { LIBC_NAMESPACE::regfree(&alt_re); });
    regmatch_t alt_pm[3] = {{42, 99}, {42, 99}, {42, 99}};
    ASSERT_EQ(LIBC_NAMESPACE::regexec(&alt_re, "cd", 3, alt_pm, 0), 0);
    EXPECT_EQ(alt_pm[0].rm_so, regoff_t(0));
    EXPECT_EQ(alt_pm[0].rm_eo, regoff_t(2));
    EXPECT_EQ(alt_pm[1].rm_so, regoff_t(-1));
    EXPECT_EQ(alt_pm[1].rm_eo, regoff_t(-1));
    EXPECT_EQ(alt_pm[2].rm_so, regoff_t(1));
    EXPECT_EQ(alt_pm[2].rm_eo, regoff_t(2));
  }

  // Repeated groups fail closed with REG_BADPAT when requested (CL 17 guard),
  // while nmatch == 1 or requesting only an earlier non-repeating group
  // succeeds.
  {
    regex_t rep{};
    ASSERT_EQ(LIBC_NAMESPACE::regcomp(&rep, "key=([a-z]+)+", REG_EXTENDED), 0);
    scope_exit free_rep([&rep] { LIBC_NAMESPACE::regfree(&rep); });
    regmatch_t pm1[1] = {{-9, -9}};
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&rep, "key=abc", 1, pm1, 0), 0);
    EXPECT_EQ(pm1[0].rm_so, regoff_t(0));
    EXPECT_EQ(pm1[0].rm_eo, regoff_t(7));

    regmatch_t pm2[2] = {{1, 2}, {3, 4}};
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&rep, "key=abc", 2, pm2, 0), REG_BADPAT);
    EXPECT_EQ(pm2[0].rm_so, regoff_t(-1));
    EXPECT_EQ(pm2[1].rm_so, regoff_t(-1));

    regex_t mixed{};
    ASSERT_EQ(LIBC_NAMESPACE::regcomp(&mixed, "([a-z]+):(b)+", REG_EXTENDED),
              0);
    scope_exit free_mixed([&mixed] { LIBC_NAMESPACE::regfree(&mixed); });
    ASSERT_EQ(LIBC_NAMESPACE::regexec(&mixed, "foo:bb", 2, pm2, 0), 0);
    EXPECT_EQ(pm2[1].rm_so, regoff_t(0));
    EXPECT_EQ(pm2[1].rm_eo, regoff_t(3));
  }

  // Groupless pattern with nmatch > 1 fills pmatch[0] and sets trailing slots
  // to {-1, -1}.
  regex_t plain{};
  ASSERT_EQ(LIBC_NAMESPACE::regcomp(&plain, "key=[a-z]+", REG_EXTENDED), 0);
  scope_exit free_plain([&plain] { LIBC_NAMESPACE::regfree(&plain); });
  ASSERT_EQ(plain.re_nsub, size_t(0));
  regmatch_t pm3[3] = {{1, 2}, {3, 4}, {5, 6}};
  EXPECT_EQ(LIBC_NAMESPACE::regexec(&plain, "key=abc", 3, pm3, 0), 0);
  EXPECT_EQ(pm3[0].rm_so, regoff_t(0));
  EXPECT_EQ(pm3[0].rm_eo, regoff_t(7));
  EXPECT_EQ(pm3[1].rm_so, regoff_t(-1));
  EXPECT_EQ(pm3[1].rm_eo, regoff_t(-1));
  EXPECT_EQ(pm3[2].rm_so, regoff_t(-1));
  EXPECT_EQ(pm3[2].rm_eo, regoff_t(-1));
}

TEST(LlvmLibcRegexSubmatchTest, LongInputSpans) {
  char buf[193];
  for (size_t i = 0; i < 192; ++i)
    buf[i] = 'x';
  buf[192] = '\0';

  // Match near the start of the buffer.
  buf[10] = 'f';
  buf[11] = 'o';
  buf[12] = 'o';
  expect_span("foo", buf, 10, 13);

  // Match near the end of the buffer.
  buf[10] = 'x';
  buf[11] = 'x';
  buf[12] = 'x';
  buf[180] = 'f';
  buf[181] = 'o';
  buf[182] = 'o';
  expect_span("foo", buf, 180, 183);

  // The leftmost match is the single 'a'; the b.* branch must not extend it.
  buf[0] = 'a';
  for (size_t i = 1; i < 192; ++i)
    buf[i] = 'b';
  expect_span("a|b.*", buf, 0, 1);
}

TEST(LlvmLibcRegexSubmatchTest, StartEndSlicesAndEmbeddedNul) {
  // Off-by-one slice boundaries and base_offset reporting.
  {
    regex_t foo{};
    ASSERT_EQ(LIBC_NAMESPACE::regcomp(&foo, "foo", REG_EXTENDED), 0);
    scope_exit free_foo([&foo] { LIBC_NAMESPACE::regfree(&foo); });

    regmatch_t pm[1] = {{1, 7}};
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&foo, "foo bar", 1, pm, REG_STARTEND),
              REG_NOMATCH);
    EXPECT_EQ(pm[0].rm_so, regoff_t(1));
    EXPECT_EQ(pm[0].rm_eo, regoff_t(7));

    pm[0] = {0, 2};
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&foo, "foo bar", 1, pm, REG_STARTEND),
              REG_NOMATCH);

    pm[0] = {0, 3};
    ASSERT_EQ(LIBC_NAMESPACE::regexec(&foo, "foo bar", 1, pm, REG_STARTEND), 0);
    EXPECT_EQ(pm[0].rm_so, regoff_t(0));
    EXPECT_EQ(pm[0].rm_eo, regoff_t(3));

    // nmatch == 0 reads pmatch[0] bounds without modifying pmatch[0].
    pm[0] = {0, 7};
    ASSERT_EQ(LIBC_NAMESPACE::regexec(&foo, "foo bar", 0, pm, REG_STARTEND), 0);
    EXPECT_EQ(pm[0].rm_so, regoff_t(0));
    EXPECT_EQ(pm[0].rm_eo, regoff_t(7));

    // Invalid REG_STARTEND arguments return REG_INVARG.
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&foo, "foo", 1, nullptr, REG_STARTEND),
              REG_INVARG);
    pm[0] = {-1, 3};
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&foo, "foo", 1, pm, REG_STARTEND),
              REG_INVARG);
    pm[0] = {3, 2};
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&foo, "foo", 1, pm, REG_STARTEND),
              REG_INVARG);
  }

  // Non-zero base_offset, empty slices, REG_NOSUB read-only pmatch, and
  // slice-local anchors.
  {
    regex_t bar{};
    ASSERT_EQ(LIBC_NAMESPACE::regcomp(&bar, "^bar$", REG_EXTENDED), 0);
    scope_exit free_bar([&bar] { LIBC_NAMESPACE::regfree(&bar); });
    regmatch_t pm[1] = {{4, 7}};
    ASSERT_EQ(LIBC_NAMESPACE::regexec(&bar, "foo bar baz", 1, pm, REG_STARTEND),
              0);
    EXPECT_EQ(pm[0].rm_so, regoff_t(4));
    EXPECT_EQ(pm[0].rm_eo, regoff_t(7));

    pm[0] = {4, 7};
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&bar, "foo bar baz", 1, pm,
                                      REG_STARTEND | REG_NOTBOL),
              REG_NOMATCH);

    regex_t nosub{};
    ASSERT_EQ(LIBC_NAMESPACE::regcomp(&nosub, "bar", REG_EXTENDED | REG_NOSUB),
              0);
    scope_exit free_nosub([&nosub] { LIBC_NAMESPACE::regfree(&nosub); });
    pm[0] = {0, 11};
    ASSERT_EQ(
        LIBC_NAMESPACE::regexec(&nosub, "foo bar baz", 1, pm, REG_STARTEND), 0);
    EXPECT_EQ(pm[0].rm_so, regoff_t(0));
    EXPECT_EQ(pm[0].rm_eo, regoff_t(11));

    regex_t empty_re{};
    ASSERT_EQ(LIBC_NAMESPACE::regcomp(&empty_re, "", REG_EXTENDED), 0);
    scope_exit free_empty([&empty_re] { LIBC_NAMESPACE::regfree(&empty_re); });
    pm[0] = {3, 3};
    ASSERT_EQ(LIBC_NAMESPACE::regexec(&empty_re, "abcdef", 1, pm, REG_STARTEND),
              0);
    EXPECT_EQ(pm[0].rm_so, regoff_t(3));
    EXPECT_EQ(pm[0].rm_eo, regoff_t(3));
  }

  // Embedded NUL bytes match uniformly across '.', '[^x]', '\D', '\S', '\W'
  // under REG_STARTEND, while near-misses and '\d' reject them.
  const char nul_mid[] = {'a', '\0', 'c'};
  const char nul_two[] = {'a', '\0', '\0', 'c'};
  const char no_nul[] = {'a', 'c'};
  const char *const nul_pats[] = {"a.c", "a[^x]c", R"(a\Dc)", R"(a\Sc)",
                                  R"(a\Wc)"};
  for (const char *pat : nul_pats) {
    regex_t preg{};
    ASSERT_EQ(LIBC_NAMESPACE::regcomp(&preg, pat, REG_EXTENDED), 0);
    scope_exit free_p([&preg] { LIBC_NAMESPACE::regfree(&preg); });

    regmatch_t pm[1] = {{0, 3}};
    ASSERT_EQ(LIBC_NAMESPACE::regexec(&preg, nul_mid, 1, pm, REG_STARTEND), 0);
    EXPECT_EQ(pm[0].rm_so, regoff_t(0));
    EXPECT_EQ(pm[0].rm_eo, regoff_t(3));

    pm[0] = {0, 4};
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, nul_two, 1, pm, REG_STARTEND),
              REG_NOMATCH);
    pm[0] = {0, 2};
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, no_nul, 1, pm, REG_STARTEND),
              REG_NOMATCH);
  }

  regex_t digit_re{};
  ASSERT_EQ(LIBC_NAMESPACE::regcomp(&digit_re, R"(a\dc)", REG_EXTENDED), 0);
  scope_exit free_digit([&digit_re] { LIBC_NAMESPACE::regfree(&digit_re); });
  regmatch_t pm[1] = {{0, 3}};
  EXPECT_EQ(LIBC_NAMESPACE::regexec(&digit_re, nul_mid, 1, pm, REG_STARTEND),
            REG_NOMATCH);
}

#if defined(LIBC_ADD_NULL_CHECKS)
TEST(LlvmLibcRegexSubmatchTest, PmatchNullPointerCrash) {
  regex_t preg{};
  ASSERT_EQ(LIBC_NAMESPACE::regcomp(&preg, "a", REG_EXTENDED), 0);
  scope_exit free_guard([&preg] { LIBC_NAMESPACE::regfree(&preg); });
  ASSERT_DEATH([&preg] { LIBC_NAMESPACE::regexec(&preg, "a", 1, nullptr, 0); },
               WITH_SIGNAL(-1));
  // Null check must trigger before matching even on a non-matching input.
  ASSERT_DEATH([&preg] { LIBC_NAMESPACE::regexec(&preg, "b", 1, nullptr, 0); },
               WITH_SIGNAL(-1));
}
#endif // defined(LIBC_ADD_NULL_CHECKS)
