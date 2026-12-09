//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Unit tests for REG_ICASE and REG_NOSPEC flags in POSIX regex.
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

void check_match(const char *pattern, const char *input, int cflags,
                 int expected_rc = 0, regoff_t expected_so = -1,
                 regoff_t expected_eo = -1) {
  regex_t preg{};
  ASSERT_EQ(LIBC_NAMESPACE::regcomp(&preg, pattern, cflags), 0)
      << "pattern " << pattern << "\n";
  scope_exit free_guard([&preg] { LIBC_NAMESPACE::regfree(&preg); });

  regmatch_t pm[1] = {{-9, -9}};
  const size_t nmatch = (cflags & REG_NOSUB) ? 0 : 1;
  regmatch_t *pm_ptr = (cflags & REG_NOSUB) ? nullptr : pm;
  EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, input, nmatch, pm_ptr, 0),
            expected_rc)
      << "pattern " << pattern << ", input " << input << "\n";
  if (expected_rc == 0 && !(cflags & REG_NOSUB) && expected_so >= 0) {
    EXPECT_EQ(pm[0].rm_so, expected_so);
    EXPECT_EQ(pm[0].rm_eo, expected_eo);
  }
}

} // namespace

TEST(LlvmLibcRegexFlagsTest, IcaseLiteralsAndMemoryCanary) {
  // Compiling a case-insensitive ASCII literal pattern must allocate zero
  // ByteSets and fit inside the initial 832-byte pool.
  LIBC_NAMESPACE::regex::ExprPool pool;
  auto root = LIBC_NAMESPACE::regex::parse_ere(
      LIBC_NAMESPACE::cpp::string_view("Hello"), REG_EXTENDED | REG_ICASE,
      pool);
  ASSERT_TRUE(root.has_value());
  EXPECT_EQ(pool.num_byte_sets(), size_t(0));
  EXPECT_LE(pool.allocated_bytes(), size_t(1024));

  const int icase = REG_EXTENDED | REG_ICASE;
  check_match("abc", "ABC", icase, 0, 0, 3);
  check_match("abc", "AbC", icase, 0, 0, 3);
  check_match("abc", "aBc", icase, 0, 0, 3);
  check_match("Hello", "say hElLo world", icase, 0, 4, 9);
  check_match("Hello", "say helo world", icase, REG_NOMATCH);

  // Non-alphabetic ASCII characters that differ only in bit 5 (0x20) must
  // never be folded together.
  check_match("@", "`", icase, REG_NOMATCH);
  check_match("`", "@", icase, REG_NOMATCH);
  check_match(R"(\[)", "{", icase, REG_NOMATCH);
  check_match(R"(\{)", "[", icase, REG_NOMATCH);
  check_match(R"(\[)", "[", icase, 0, 0, 1);
  check_match("@", "@", icase, 0, 0, 1);
}

TEST(LlvmLibcRegexFlagsTest, IcaseBracketsAndPosixClasses) {
  const int icase = REG_EXTENDED | REG_ICASE;

  check_match("^[a-c]+$", "aBcAbC", icase, 0, 0, 6);
  check_match("^[a-c]$", "d", icase, REG_NOMATCH);
  check_match("^[a-c]$", "D", icase, REG_NOMATCH);

  // Negation applies after case closure: [^a] rejects both 'a' and 'A'.
  check_match("^[^a]$", "a", icase, REG_NOMATCH);
  check_match("^[^a]$", "A", icase, REG_NOMATCH);
  check_match("^[^a]$", "b", icase, 0, 0, 1);

  // POSIX [:lower:] and [:upper:] close over both cases under REG_ICASE.
  check_match("^[[:lower:]]+$", "aBcDeF", icase, 0, 0, 6);
  check_match("^[[:upper:]]+$", "aBcDeF", icase, 0, 0, 6);
  check_match("^[[:lower:]]$", "1", icase, REG_NOMATCH);
}

TEST(LlvmLibcRegexFlagsTest, NospecLiteralPatterns) {
  // REG_NOSPEC works both with and without REG_EXTENDED and disables every
  // metacharacter and backslash escape.
  check_match("abc", "abc", REG_NOSPEC, 0, 0, 3);
  check_match("abc", "xabcy", REG_NOSPEC, 0, 1, 4);
  check_match("abc", "xyz", REG_NOSPEC, REG_NOMATCH);

  check_match("a.c", "a.c", REG_EXTENDED | REG_NOSPEC, 0, 0, 3);
  check_match("a.c", "abc", REG_EXTENDED | REG_NOSPEC, REG_NOMATCH);
  check_match("a*b", "aba*b", REG_NOSPEC, 0, 2, 5);
  check_match("a*b", "ab", REG_NOSPEC, REG_NOMATCH);
  check_match("a*b", "aaab", REG_NOSPEC, REG_NOMATCH);
  check_match(R"(.*+?^$\[(){)", R"(xx.*+?^$\[(){yy)", REG_NOSPEC, 0, 2, 13);

  // REG_NOSPEC combines cleanly with REG_ICASE and accepts empty patterns.
  check_match("a*b", "xxA*Byy", REG_NOSPEC | REG_ICASE, 0, 2, 5);
  check_match("", "abc", REG_NOSPEC, 0, 0, 0);
}
