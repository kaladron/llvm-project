//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Backtracking step-budget tests for POSIX regex backreferences.
///
/// Like regex_limits_test and regex_submatch_limits_test, these tests live in
/// their own binary because LLVM libc's hermetic test allocator uses a fixed
/// 1 MiB non-freeing bump heap, preserving headroom for functional tests in
/// regex_backref_test.
///
//===----------------------------------------------------------------------===//

#include "hdr/regex_macros.h"
#include "hdr/types/regex_t.h"
#include "hdr/types/regmatch_t.h"
#include "hdr/types/regoff_t.h"
#include "hdr/types/size_t.h"
#include "src/__support/CPP/scope.h"
#include "src/__support/macros/attributes.h"
#include "src/regex/regcomp.h"
#include "src/regex/regexec.h"
#include "src/regex/regfree.h"
#include "test/UnitTest/Test.h"

using LIBC_NAMESPACE::cpp::scope_exit;

TEST(LlvmLibcRegexBackrefLimitsTest, AmbiguousBackrefTieAndByteScanStepBudget) {
  // 161-byte matching input "aaa...a-aaa...a" (80 'a's on each side), sized to
  // exercise subgroup tie-breaking within the 1 MiB hermetic bump heap.
  LIBC_CONSTINIT static char ambig_in[162]{};
  for (size_t i = 0; i < 80; ++i) {
    ambig_in[i] = 'a';
    ambig_in[81 + i] = 'a';
  }
  ambig_in[80] = '-';
  ambig_in[161] = '\0';

  // ERE ambiguous backreference pattern: exact POSIX submatches on normal
  // input, immediate match under REG_NOSUB / nmatch <= 1, and bounded step
  // budget under subgroup tie-breaking on ambiguous matching input.
  {
    regex_t preg{};
    ASSERT_EQ(LIBC_NAMESPACE::regcomp(&preg, R"(^(([a-z]|[a-z0-9])+)-\1$)",
                                      REG_EXTENDED),
              0);
    scope_exit free_guard([&preg] { LIBC_NAMESPACE::regfree(&preg); });

    regmatch_t pm[3] = {};
    ASSERT_EQ(LIBC_NAMESPACE::regexec(&preg, "abc1-abc1", 3, pm, 0), 0);
    EXPECT_EQ(pm[0].rm_so, regoff_t(0));
    EXPECT_EQ(pm[0].rm_eo, regoff_t(9));
    EXPECT_EQ(pm[1].rm_so, regoff_t(0));
    EXPECT_EQ(pm[1].rm_eo, regoff_t(4));
    EXPECT_EQ(pm[2].rm_so, regoff_t(3));
    EXPECT_EQ(pm[2].rm_eo, regoff_t(4));

    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, ambig_in, 0, nullptr, 0), 0);

    regmatch_t pm1[1] = {{-7, -7}};
    ASSERT_EQ(LIBC_NAMESPACE::regexec(&preg, ambig_in, 1, pm1, 0), 0);
    EXPECT_EQ(pm1[0].rm_so, regoff_t(0));
    EXPECT_EQ(pm1[0].rm_eo, regoff_t(161));

    regmatch_t sentinel[3] = {{11, 22}, {33, 44}, {55, 66}};
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, ambig_in, 3, sentinel, 0),
              REG_ESPACE);
    EXPECT_EQ(sentinel[0].rm_so, regoff_t(11));
    EXPECT_EQ(sentinel[0].rm_eo, regoff_t(22));
  }
  {
    regex_t preg{};
    ASSERT_EQ(LIBC_NAMESPACE::regcomp(&preg, R"(^(([a-z]|[a-z0-9])+)-\1$)",
                                      REG_EXTENDED | REG_NOSUB),
              0);
    scope_exit free_guard([&preg] { LIBC_NAMESPACE::regfree(&preg); });
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, ambig_in, 0, nullptr, 0), 0);
  }

  // Pure POSIX BRE ambiguous backreference pattern on 161-byte input.
  {
    regex_t preg{};
    ASSERT_EQ(
        LIBC_NAMESPACE::regcomp(&preg, R"(^\(\([a-z]\{1,2\}\)\{1,\}\)-\1$)", 0),
        0);
    scope_exit free_guard([&preg] { LIBC_NAMESPACE::regfree(&preg); });
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, ambig_in, 0, nullptr, 0), 0);
    regmatch_t pm[3] = {{7, 8}, {7, 8}, {7, 8}};
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, ambig_in, 3, pm, 0), REG_ESPACE);
    EXPECT_EQ(pm[0].rm_so, regoff_t(7));
    EXPECT_EQ(pm[0].rm_eo, regoff_t(8));
  }

  // Within-limit nested empty-backref repeat followed by 13 trailing
  // alternations (8,192 ties, ~66k base Exec steps < step_limit) matches under
  // nmatch <= 1 and trips step_limit via event-trace sort/merge charging when
  // comparing subgroup event traces.
  {
    static constexpr const char *EMPTY_TIE_PAT =
        "()((\\1){10}){8}"
        "(|\\1)(|\\1)(|\\1)(|\\1)(|\\1)(|\\1)(|\\1)"
        "(|\\1)(|\\1)(|\\1)(|\\1)(|\\1)(|\\1)";
    regex_t preg{};
    ASSERT_EQ(LIBC_NAMESPACE::regcomp(&preg, EMPTY_TIE_PAT, REG_EXTENDED), 0);
    scope_exit free_guard([&preg] { LIBC_NAMESPACE::regfree(&preg); });
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, "", 0, nullptr, 0), 0);
    regmatch_t pm1[1] = {{-1, -1}};
    ASSERT_EQ(LIBC_NAMESPACE::regexec(&preg, "", 1, pm1, 0), 0);
    EXPECT_EQ(pm1[0].rm_so, regoff_t(0));
    EXPECT_EQ(pm1[0].rm_eo, regoff_t(0));
    regmatch_t pm[3] = {{3, 4}, {3, 4}, {3, 4}};
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, "", 3, pm, 0), REG_ESPACE);
    EXPECT_EQ(pm[0].rm_so, regoff_t(3));
    EXPECT_EQ(pm[0].rm_eo, regoff_t(4));
  }

  // Multi-chunk backreference byte scans where base Exec steps (~25k across
  // 8,100 bounded splits) stay well below step_limit (109,536), so only the
  // 1-per-16-byte comparison charge (8,100 * 13 = 105,300 steps across 208-byte
  // captures) trips REG_ESPACE instead of finishing with REG_NOMATCH.
  {
    LIBC_CONSTINIT static char scan_in[597]{};
    for (size_t i = 0; i < 207; ++i)
      scan_in[i] = 'a';
    scan_in[207] = 'b';
    for (size_t i = 208; i < 596; ++i)
      scan_in[i] = 'a';
    scan_in[596] = '\0';

    regex_t preg{};
    ASSERT_EQ(LIBC_NAMESPACE::regcomp(&preg, R"(^(a+b)a{1,90}a{1,90}\1$)",
                                      REG_EXTENDED),
              0);
    scope_exit free_guard([&preg] { LIBC_NAMESPACE::regfree(&preg); });
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, "abaaab", 0, nullptr, 0), 0);
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, scan_in, 0, nullptr, 0),
              REG_ESPACE);
  }

  // Mismatch on the 64th byte of a 64-byte chunk (j == 63): base Exec steps
  // (~68k across 22,500 bounded splits) stay below step_limit (106,848), so all
  // 4 16-byte step units (22,500 * 4 = 90,000 steps) are required to trip
  // REG_ESPACE instead of returning REG_NOMATCH.
  {
    LIBC_CONSTINIT static char chunk64_in[429]{};
    for (size_t i = 0; i < 63; ++i)
      chunk64_in[i] = 'a';
    chunk64_in[63] = 'b';
    for (size_t i = 64; i < 428; ++i)
      chunk64_in[i] = 'a';
    chunk64_in[428] = '\0';

    regex_t preg{};
    ASSERT_EQ(LIBC_NAMESPACE::regcomp(&preg, R"(^(a+b)a{1,150}a{1,150}\1$)",
                                      REG_EXTENDED),
              0);
    scope_exit free_guard([&preg] { LIBC_NAMESPACE::regfree(&preg); });
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, "abaaab", 0, nullptr, 0), 0);
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, chunk64_in, 0, nullptr, 0),
              REG_ESPACE);
  }
}
