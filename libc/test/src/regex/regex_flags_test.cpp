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
#include "src/__support/macros/attributes.h"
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
  // REG_NOSPEC disables every metacharacter and backslash escape; combining it
  // with REG_EXTENDED is rejected with REG_INVARG (matching BSD).
  {
    regex_t preg{};
    EXPECT_EQ(LIBC_NAMESPACE::regcomp(&preg, "a.c", REG_EXTENDED | REG_NOSPEC),
              REG_INVARG);
    LIBC_NAMESPACE::regfree(&preg);
  }
  check_match("abc", "abc", REG_NOSPEC, 0, 0, 3);
  check_match("abc", "xabcy", REG_NOSPEC, 0, 1, 4);
  check_match("abc", "xyz", REG_NOSPEC, REG_NOMATCH);

  check_match("a.c", "a.c", REG_NOSPEC, 0, 0, 3);
  check_match("a.c", "abc", REG_NOSPEC, REG_NOMATCH);
  check_match("a*b", "aba*b", REG_NOSPEC, 0, 2, 5);
  check_match("a*b", "ab", REG_NOSPEC, REG_NOMATCH);
  check_match("a*b", "aaab", REG_NOSPEC, REG_NOMATCH);
  check_match(R"(.*+?^$\[(){)", R"(xx.*+?^$\[(){yy)", REG_NOSPEC, 0, 2, 13);

  // REG_NOSPEC combines cleanly with REG_ICASE and accepts empty patterns.
  check_match("a*b", "xxA*Byy", REG_NOSPEC | REG_ICASE, 0, 2, 5);
  check_match("", "abc", REG_NOSPEC, 0, 0, 0);
}

TEST(LlvmLibcRegexFlagsTest, WordBoundariesAndBufferAnchors) {
  // \b word boundary and near-miss rejections.
  check_match(R"(\bcat\b)", "a cat!", REG_EXTENDED, 0, 2, 5);
  check_match(R"(\bcat\b)", "cat", REG_EXTENDED, 0, 0, 3);
  check_match(R"(\bcat\b)", "catfish", REG_EXTENDED, REG_NOMATCH);
  check_match(R"(\bcat\b)", "tomcat", REG_EXTENDED, REG_NOMATCH);
  check_match(R"(\bcat\b)", "scat", REG_EXTENDED, REG_NOMATCH);
  check_match(R"(\bcat\b)", "_cat_", REG_EXTENDED, REG_NOMATCH);

  // \B non-word boundary.
  check_match(R"(\Bcat\B)", "scatter", REG_EXTENDED, 0, 1, 4);
  check_match(R"(\Bcat\B)", "cat", REG_EXTENDED, REG_NOMATCH);
  check_match(R"(\Bcat\B)", "catfish", REG_EXTENDED, REG_NOMATCH);
  check_match(R"(\Bcat\B)", "tomcat", REG_EXTENDED, REG_NOMATCH);

  // \< / [[:<:]] start-of-word and \> / [[:>:]] end-of-word (ERE and BRE).
  check_match(R"(\<cat)", "catfish", REG_EXTENDED, 0, 0, 3);
  check_match(R"(\<cat)", "cat", REG_EXTENDED, 0, 0, 3);
  check_match(R"(\<cat)", "tomcat", REG_EXTENDED, REG_NOMATCH);
  check_match("[[:<:]]cat", "x-catfish", 0, 0, 2, 5);
  check_match("[[:<:]]cat", "tomcat", 0, REG_NOMATCH);

  check_match(R"(cat\>)", "tomcat", REG_EXTENDED, 0, 3, 6);
  check_match(R"(cat\>)", "cat", REG_EXTENDED, 0, 0, 3);
  check_match(R"(cat\>)", "catfish", REG_EXTENDED, REG_NOMATCH);
  check_match("cat[[:>:]]", "tomcat-x", 0, 0, 3, 6);
  check_match("cat[[:>:]]", "catfish", 0, REG_NOMATCH);

  // Non-ASCII bytes (> 0x7F) are non-word characters in the C/POSIX locale.
  check_match(R"(\bcat\b)",
              "\xC3\xA9"
              "cat\xC3\xA9",
              REG_EXTENDED, 0, 2, 5);

  // Empty string has no word boundary (\B matches, \b / \< / \> do not).
  check_match(R"(\B)", "", REG_EXTENDED, 0, 0, 0);
  check_match(R"(\b)", "", REG_EXTENDED, REG_NOMATCH);
  check_match(R"(\<)", "", REG_EXTENDED, REG_NOMATCH);
  check_match(R"(\>)", "", REG_EXTENDED, REG_NOMATCH);

  // Buffer anchors \A / \` and \z / \' ignore embedded newlines even under
  // REG_NEWLINE and are unaffected by REG_NOTBOL / REG_NOTEOL (matching glibc
  // \` / \').  \Z is not aliased to \z and matches literal 'Z'.
  check_match(R"(\Afoo)", "foo\nbar", REG_EXTENDED | REG_NEWLINE, 0, 0, 3);
  check_match(R"(\Afoo)", "bar\nfoo", REG_EXTENDED | REG_NEWLINE, REG_NOMATCH);
  check_match(R"(\`foo)", "bar\nfoo", REG_EXTENDED | REG_NEWLINE, REG_NOMATCH);
  check_match(R"(foo\Z)", "fooZ", REG_EXTENDED | REG_NEWLINE, 0, 0, 4);
  check_match(R"(foo\Z)", "bar\nfoo", REG_EXTENDED | REG_NEWLINE, REG_NOMATCH);
  check_match(R"(foo\z)", "bar\nfoo", REG_EXTENDED | REG_NEWLINE, 0, 4, 7);
  check_match(R"(foo\z)", "foo\nbar", REG_EXTENDED | REG_NEWLINE, REG_NOMATCH);
  check_match(R"(foo\')", "foo\nbar", REG_EXTENDED | REG_NEWLINE, REG_NOMATCH);
  check_match(R"(foo\')", "bar\nfoo", REG_EXTENDED | REG_NEWLINE, 0, 4, 7);
  {
    regex_t preg{};
    ASSERT_EQ(LIBC_NAMESPACE::regcomp(&preg, R"(\`foo\')", REG_EXTENDED), 0);
    scope_exit free_guard([&preg] { LIBC_NAMESPACE::regfree(&preg); });
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, "foo", 0, nullptr,
                                      REG_NOTBOL | REG_NOTEOL),
              0);
  }
  {
    regex_t preg{};
    ASSERT_EQ(LIBC_NAMESPACE::regcomp(&preg, R"(\Afoo\z)", REG_EXTENDED), 0);
    scope_exit free_guard([&preg] { LIBC_NAMESPACE::regfree(&preg); });
    EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, "foo", 0, nullptr,
                                      REG_NOTBOL | REG_NOTEOL),
              0);
  }

  // Compound extended-anchor alternation/concatenation nullability and
  // subgroup capture.
  {
    regex_t preg{};
    ASSERT_EQ(LIBC_NAMESPACE::regcomp(&preg, R"(\<([a-z]+)\>)", REG_EXTENDED),
              0);
    scope_exit free_guard([&preg] { LIBC_NAMESPACE::regfree(&preg); });
    regmatch_t pm[2] = {};
    ASSERT_EQ(LIBC_NAMESPACE::regexec(&preg, "123 foo 456", 2, pm, 0), 0);
    EXPECT_EQ(pm[0].rm_so, regoff_t(4));
    EXPECT_EQ(pm[0].rm_eo, regoff_t(7));
    EXPECT_EQ(pm[1].rm_so, regoff_t(4));
    EXPECT_EQ(pm[1].rm_eo, regoff_t(7));
  }

  // REG_NOSPEC literal patterns are also bounded by ExprPool::MAX_NODE_LIMIT
  // (9999 'a's returns REG_ESPACE).
  {
    LIBC_CONSTINIT static char lit_9999[10000]{};
    for (size_t i = 0; i < 9999; ++i)
      lit_9999[i] = 'a';
    lit_9999[9999] = '\0';
    regex_t preg{};
    EXPECT_EQ(LIBC_NAMESPACE::regcomp(&preg, lit_9999, REG_NOSPEC | REG_NOSUB),
              REG_ESPACE);
    LIBC_NAMESPACE::regfree(&preg);
  }
}
