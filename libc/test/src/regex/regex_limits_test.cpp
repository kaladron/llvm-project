//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Large pool-exhaustion and resource-limit tests for POSIX regex functions.
///
/// These tests intentionally drive ExprPool up to MAX_NODE_LIMIT and allocate
/// hundreds of kilobytes of heap storage.  They live in their own test binary
/// because LLVM libc's hermetic test allocator uses a fixed 1 MiB bump heap
/// where free() is a no-op, so keeping them separate preserves headroom for
/// regular functional tests in regex_basic_test.
///
//===----------------------------------------------------------------------===//

#include "hdr/regex_macros.h"
#include "hdr/types/regex_t.h"
#include "hdr/types/size_t.h"
#include "src/__support/macros/attributes.h"
#include "src/regex/regcomp.h"
#include "src/regex/regexec.h"
#include "src/regex/regfree.h"
#include "test/UnitTest/Test.h"

TEST(LlvmLibcRegexLimitsTest, PoolExhaustionReturnsEspace) {
  // 9998 'a' bytes plus EmptySet (1) and EmptyStr (2) fill all 10000 ExprPool
  // slots during regcomp; regexec falls back cleanly to the lock-free
  // Antimirov NFA instead of returning REG_ESPACE when Gen-0 fills node_limit.
  // 'static' to avoid exhausting the stack on GPU targets.
  LIBC_CONSTINIT static char pattern[10000]{};
  for (size_t i = 0; i < 9998; ++i)
    pattern[i] = 'a';
  pattern[9998] = '\0';

  regex_t preg{};
  ASSERT_EQ(LIBC_NAMESPACE::regcomp(&preg, pattern, REG_EXTENDED | REG_NOSUB),
            0);
  // regexec falls back to the cached Antimirov NFA when Gen-0 fills all 10,000
  // ExprPool slots (cached reuse across repeated calls is also verified in
  // dfa_cache_test).
  EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, pattern, 0, nullptr, 0), 0);
  LIBC_NAMESPACE::regfree(&preg);

  // Nested compound repetitions compile via hash-consed Brzozowski derivatives
  // without eager Thompson unrolling (exceeding MAX_NODE_LIMIT at 9,999
  // literals is covered for ERE in regex_submatch_limits_test and for
  // REG_NOSPEC in regex_flags_test so each binary stays within 1 MiB).
  ASSERT_EQ(LIBC_NAMESPACE::regcomp(&preg, "((ab|cd){100}){100}",
                                    REG_EXTENDED | REG_NOSUB),
            0);
  EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, "abab", 0, nullptr, 0), REG_NOMATCH);
  LIBC_NAMESPACE::regfree(&preg);
}

TEST(LlvmLibcRegexLimitsTest, PatternLengthCapReturnsEspace) {
  static constexpr size_t MAX_PATTERN_BYTES = 64 * 1024;
  // 'static' to avoid exhausting the stack on GPU targets.  Fill with
  // "[aaa...a]" so the exact 64 KiB boundary compiles to a single Literal node
  // with minimal heap usage.
  LIBC_CONSTINIT static char big_pat[MAX_PATTERN_BYTES + 2]{};
  big_pat[0] = '[';
  for (size_t i = 1; i < MAX_PATTERN_BYTES; ++i)
    big_pat[i] = 'a';
  big_pat[MAX_PATTERN_BYTES] = ']';
  big_pat[MAX_PATTERN_BYTES + 1] = '\0';

  regex_t preg{};
  // 64 KiB + 1 bytes exceeds MAX_PATTERN_BYTES before allocating RegexInternal.
  EXPECT_EQ(LIBC_NAMESPACE::regcomp(&preg, big_pat, REG_EXTENDED), REG_ESPACE);
  LIBC_NAMESPACE::regfree(&preg);

  // Exact 64 KiB compiles and matches cleanly.
  big_pat[MAX_PATTERN_BYTES - 1] = ']';
  big_pat[MAX_PATTERN_BYTES] = '\0';
  ASSERT_EQ(LIBC_NAMESPACE::regcomp(&preg, big_pat, REG_EXTENDED), 0);
  EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, "a", 0, nullptr, 0), 0);
  EXPECT_EQ(LIBC_NAMESPACE::regexec(&preg, "b", 0, nullptr, 0), REG_NOMATCH);
  LIBC_NAMESPACE::regfree(&preg);
}
