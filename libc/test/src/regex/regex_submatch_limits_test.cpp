//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Pool-limit tests for patterns compiled to report match offsets.
///
/// Like regex_limits_test, these tests fill ExprPool up to MAX_NODE_LIMIT.
/// They live in their own test binary because the hermetic test heap is a
/// fixed 1 MiB that is never freed, and regex_limits_test already uses most of
/// it.
///
//===----------------------------------------------------------------------===//

#include "hdr/regex_macros.h"
#include "hdr/types/regex_t.h"
#include "hdr/types/regmatch_t.h"
#include "hdr/types/size_t.h"
#include "src/__support/macros/attributes.h"
#include "src/regex/regcomp.h"
#include "src/regex/regexec.h"
#include "src/regex/regfree.h"
#include "test/UnitTest/Test.h"

TEST(LlvmLibcRegexSubmatchLimitsTest, ReversedPatternGetsOwnAllowance) {
  // With a dedicated reverse allowance, 6,000 cycling literals compile and
  // report exact match offsets without REG_NOSUB (previously failed with
  // REG_ESPACE when forward and reversed ASTs shared MAX_NODE_LIMIT).
  static constexpr char CYCLE[] = "abcdefghij";
  // 'static' to avoid exhausting the stack on GPU targets.
  LIBC_CONSTINIT static char pattern[6001]{};
  for (size_t i = 0; i < 6000; ++i)
    pattern[i] = CYCLE[i % (sizeof(CYCLE) - 1)];

  regex_t preg{};
  ASSERT_EQ(LIBC_NAMESPACE::regcomp(&preg, pattern, REG_EXTENDED), 0);
  regmatch_t pm[1]{};
  EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, "abcdefghij", 1, pm, 0),
            REG_NOMATCH);
  LIBC_NAMESPACE::regfree(&preg);

  // Exceeding MAX_NODE_LIMIT on the forward parse (9,999 cycling chars) still
  // fails cleanly with REG_ESPACE and leaves regfree a safe no-op.
  LIBC_CONSTINIT static char over_limit[10000]{};
  for (size_t i = 0; i < 9999; ++i)
    over_limit[i] = CYCLE[i % (sizeof(CYCLE) - 1)];
  EXPECT_EQ(LIBC_NAMESPACE::regcomp(&preg, over_limit, REG_EXTENDED),
            REG_ESPACE);
  LIBC_NAMESPACE::regfree(&preg);
}
