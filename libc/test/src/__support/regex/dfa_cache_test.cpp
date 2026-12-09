//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Unit tests for byte equivalence classes and premultiplied DFACache.
///
//===----------------------------------------------------------------------===//

#include "hdr/regex_macros.h"
#include "hdr/stdint_proxy.h"
#include "hdr/types/size_t.h"
#include "src/__support/CPP/string_view.h"
#include "src/__support/error_or.h"
#include "src/__support/macros/attributes.h"
#include "src/__support/regex/regex_ast.h"
#include "src/__support/regex/regex_dfa_cache.h"
#include "src/__support/regex/regex_expr_pool.h"
#include "src/__support/regex/regex_internal.h"
#include "src/__support/regex/regex_matcher.h"
#include "src/__support/regex/regex_parser.h"
#include "test/UnitTest/Test.h"

using LIBC_NAMESPACE::ErrorOr;
using LIBC_NAMESPACE::cpp::string_view;
using LIBC_NAMESPACE::regex::DFACache;
using LIBC_NAMESPACE::regex::ExprId;
using LIBC_NAMESPACE::regex::ExprPool;
using LIBC_NAMESPACE::regex::MatchResult;
using LIBC_NAMESPACE::regex::MatchSpan;
using LIBC_NAMESPACE::regex::RegexInternal;

namespace {

bool compile_internal(string_view pat, int cflags, RegexInternal &out) {
  ErrorOr<ExprId> r = LIBC_NAMESPACE::regex::parse_ere(pat, cflags, out.pool);
  if (!r.has_value())
    return false;
  out.pool.grant_reverse_allowance();
  ErrorOr<ExprId> rev = LIBC_NAMESPACE::regex::reverse_expr(*r, out.pool);
  if (!rev.has_value())
    return false;
  if (!out.pool.freeze_compile_generation())
    return false;
  out.root = *r;
  out.reversed_root = *rev;
  out.cflags = cflags;
  return true;
}

} // namespace

TEST(LlvmLibcRegexDfaCacheTest, ByteEquivalenceClasses) {
  {
    RegexInternal ri;
    ASSERT_TRUE(compile_internal("hello", REG_EXTENDED, ri));
    DFACache cache;
    ASSERT_TRUE(cache.init(ri.pool, ri.cflags));
    // Distinct classes: 'h', 'e', 'l', 'o', and everything else.
    EXPECT_EQ(cache.class_count(), uint16_t(5));
    EXPECT_EQ(cache.byte_class('a'), cache.byte_class('z'));
    EXPECT_NE(cache.byte_class('h'), cache.byte_class('e'));
    EXPECT_NE(cache.byte_class('e'), cache.byte_class('l'));
    EXPECT_NE(cache.byte_class('l'), cache.byte_class('o'));
    EXPECT_NE(cache.byte_class('o'), cache.byte_class('a'));
  }

  {
    RegexInternal ri;
    ASSERT_TRUE(compile_internal("[0-9]+", REG_EXTENDED, ri));
    DFACache cache;
    ASSERT_TRUE(cache.init(ri.pool, ri.cflags));
    EXPECT_EQ(cache.class_count(), uint16_t(2));
    EXPECT_EQ(cache.byte_class('0'), cache.byte_class('9'));
    EXPECT_EQ(cache.byte_class('a'), cache.byte_class('Z'));
    EXPECT_NE(cache.byte_class('5'), cache.byte_class('a'));
  }

  {
    RegexInternal ri;
    ASSERT_TRUE(compile_internal("abc", REG_EXTENDED | REG_ICASE, ri));
    DFACache cache;
    ASSERT_TRUE(cache.init(ri.pool, ri.cflags));
    EXPECT_EQ(cache.class_count(), uint16_t(4));
    EXPECT_EQ(cache.byte_class('a'), cache.byte_class('A'));
    EXPECT_EQ(cache.byte_class('b'), cache.byte_class('B'));
    EXPECT_EQ(cache.byte_class('c'), cache.byte_class('C'));
    EXPECT_NE(cache.byte_class('a'), cache.byte_class('b'));
  }

  {
    RegexInternal ri;
    ASSERT_TRUE(compile_internal("^a$", REG_EXTENDED | REG_NEWLINE, ri));
    DFACache cache;
    ASSERT_TRUE(cache.init(ri.pool, ri.cflags));
    // Classes: 'a', '\n', and other.
    EXPECT_EQ(cache.class_count(), uint16_t(3));
    EXPECT_NE(cache.byte_class('\n'), cache.byte_class('x'));
  }

  {
    RegexInternal ri;
    ASSERT_TRUE(compile_internal(R"(\bfoo\b)", REG_EXTENDED, ri));
    DFACache cache;
    ASSERT_TRUE(cache.init(ri.pool, ri.cflags));
    EXPECT_NE(cache.byte_class('a'), cache.byte_class(' '));
  }
}

TEST(LlvmLibcRegexDfaCacheTest, WarmStabilisationAndEviction) {
  RegexInternal ri;
  ASSERT_TRUE(compile_internal("[a-z]+:[0-9]+", REG_EXTENDED, ri));
  EXPECT_EQ(ri.dfa_cache.get(), nullptr);

  MatchSpan sp{};
  ASSERT_EQ(LIBC_NAMESPACE::regex::match_span(ri, "xx alpha:42 yy", sp),
            MatchResult::Match);
  EXPECT_EQ(sp.start, size_t(3));
  EXPECT_EQ(sp.end, size_t(11));
  ASSERT_NE(ri.dfa_cache.get(), nullptr);
  EXPECT_GT(ri.dfa_cache->cached_states(), uint16_t(0));

  // Warm with both non-matching and multi-digit matching inputs across all
  // byte classes, then verify 200 read-only warm calls hit with 0 misses.
  EXPECT_EQ(LIBC_NAMESPACE::regex::match(ri, "___:abc 999"),
            MatchResult::NoMatch);
  ASSERT_EQ(LIBC_NAMESPACE::regex::match_span(ri, "  hello:987654  ", sp),
            MatchResult::Match);
  EXPECT_EQ(sp.start, size_t(2));
  EXPECT_EQ(sp.end, size_t(14));

  const size_t warm_nodes = ri.pool.size();
  const uint16_t warm_states = ri.dfa_cache->cached_states();
  for (int i = 0; i < 200; ++i) {
    auto warm_span =
        LIBC_NAMESPACE::regex::try_match_span_warm(ri, "  world:1234567  ", sp);
    ASSERT_TRUE(warm_span.has_value());
    EXPECT_EQ(*warm_span, MatchResult::Match);
    EXPECT_EQ(sp.start, size_t(2));
    EXPECT_EQ(sp.end, size_t(15));
    auto warm_nomatch =
        LIBC_NAMESPACE::regex::try_match_warm(ri, "no_digits_here_12345");
    ASSERT_TRUE(warm_nomatch.has_value());
    EXPECT_EQ(*warm_nomatch, MatchResult::NoMatch);
  }
  EXPECT_EQ(ri.pool.size(), warm_nodes);
  EXPECT_EQ(ri.dfa_cache->cached_states(), warm_states);

  // Explicit cache eviction & flush recovers cleanly on subsequent matches.
  const uint32_t gen_before = ri.dfa_cache->generation();
  ri.dfa_cache->flush();
  EXPECT_EQ(ri.dfa_cache->cached_states(), uint16_t(0));
  EXPECT_NE(ri.dfa_cache->generation(), gen_before);
  ASSERT_EQ(LIBC_NAMESPACE::regex::match_span(ri, "ok:1", sp),
            MatchResult::Match);
  EXPECT_EQ(sp.start, size_t(0));
  EXPECT_EQ(sp.end, size_t(4));
}

TEST(LlvmLibcRegexDfaCacheTest, AnchoredUniversalStarAndFlushCoherence) {
  {
    RegexInternal ri;
    ASSERT_TRUE(compile_internal("^foo.*bar$", REG_EXTENDED, ri));
    MatchSpan sp{};
    ASSERT_EQ(LIBC_NAMESPACE::regex::match_span(ri, "foo12345bar", sp),
              MatchResult::Match);
    EXPECT_EQ(sp.start, size_t(0));
    EXPECT_EQ(sp.end, size_t(11));
    EXPECT_EQ(LIBC_NAMESPACE::regex::match_span(ri, "xfoo12345bar", sp),
              MatchResult::NoMatch);
    EXPECT_EQ(LIBC_NAMESPACE::regex::match_span(ri, "foo12345barx", sp),
              MatchResult::NoMatch);
    EXPECT_EQ(
        LIBC_NAMESPACE::regex::match_span(ri, "foo12345bar", sp, REG_NOTBOL),
        MatchResult::NoMatch);
    EXPECT_EQ(
        LIBC_NAMESPACE::regex::match_span(ri, "foo12345bar", sp, REG_NOTEOL),
        MatchResult::NoMatch);
  }

  {
    // Universal star early exit inside DFACache on warm runs.
    RegexInternal ri;
    ASSERT_TRUE(compile_internal("foo.*", REG_EXTENDED, ri));
    MatchSpan sp{};
    for (int i = 0; i < 4; ++i) {
      ASSERT_EQ(LIBC_NAMESPACE::regex::match_span(ri, "xxfooyyyyyy", sp),
                MatchResult::Match);
      EXPECT_EQ(sp.start, size_t(2));
      EXPECT_EQ(sp.end, size_t(11));
    }
  }

  {
    // Cache eviction under state-table overflow on an alphabet-rich pattern.
    RegexInternal ri;
    ASSERT_TRUE(compile_internal("(a|b){12}a", REG_EXTENDED, ri));
    char buf[20]{};
    for (uint32_t m = 0; m < 64; ++m) {
      buf[0] = 'z';
      for (size_t i = 0; i < 12; ++i)
        buf[1 + i] = (((m * 37u) >> (i % 12)) & 1u) ? 'a' : 'b';
      buf[13] = 'a';
      buf[14] = 'z';
      MatchSpan sp{};
      ASSERT_EQ(
          LIBC_NAMESPACE::regex::match_span(ri, string_view(buf, 15), sp),
          MatchResult::Match);
      EXPECT_EQ(sp.start, size_t(1));
      EXPECT_EQ(sp.end, size_t(14));
    }
  }
}

TEST(LlvmLibcRegexDfaCacheTest, AntimirovBitVecAndAnchorEdgeCases) {
  struct Case {
    string_view pat;
    string_view in;
    int cflags;
    bool expect_match;
    size_t exp_so;
    size_t exp_eo;
  };
  LIBC_CONSTINIT static char buf[260]{};
  for (size_t i = 0; i < 258; ++i)
    buf[i] = 'a';
  buf[258] = '\0';

  const Case cases[] = {
      {"^a{63}$", string_view(buf, 63), REG_EXTENDED, true, 0, 63},
      {"^a{63}$", string_view(buf, 64), REG_EXTENDED, false, 0, 0},
      {"^a{64}$", string_view(buf, 64), REG_EXTENDED, true, 0, 64},
      {"^a{64}$", string_view(buf, 63), REG_EXTENDED, false, 0, 0},
      {"^a{255}$", string_view(buf, 255), REG_EXTENDED, true, 0, 255},
      {"^a{255}$", string_view(buf, 254), REG_EXTENDED, false, 0, 0},
      {"^a{255}$", string_view(buf, 256), REG_EXTENDED, false, 0, 0},
      {"a{3,}", "zzaaaaaz", REG_EXTENDED, true, 2, 7},
      {"a{3,}", "zzaaz", REG_EXTENDED, false, 0, 0},
      {"a{0,3}b", "zzbzz", REG_EXTENDED, true, 2, 3},
      {"a{0,3}b", "zaaaabz", REG_EXTENDED, true, 2, 6},
      {"(a{2,3})*b", "zzaaaaab", REG_EXTENDED, true, 2, 8},
      {"(a{0,2}b?)*", "aab", REG_EXTENDED, true, 0, 3},
      {R"(\bfoo\b)", "afoo foo bar", REG_EXTENDED, true, 5, 8},
      {R"(\b)", "  abc", REG_EXTENDED, true, 2, 2},
      {"^bar$", "foo\nbar\nbaz", REG_EXTENDED | REG_NEWLINE, true, 4, 7},
  };
  constexpr size_t N = sizeof(cases) / sizeof(cases[0]);
  ExprPool pool;
  ExprId roots[N]{};
  ExprId revs[N]{};
  for (size_t i = 0; i < N; ++i) {
    ErrorOr<ExprId> r =
        LIBC_NAMESPACE::regex::parse_ere(cases[i].pat, cases[i].cflags, pool);
    ASSERT_TRUE(r.has_value());
    ErrorOr<ExprId> rv = LIBC_NAMESPACE::regex::reverse_expr(*r, pool);
    ASSERT_TRUE(rv.has_value());
    roots[i] = *r;
    revs[i] = *rv;
  }
  ASSERT_TRUE(pool.freeze_compile_generation());

  for (size_t i = 0; i < N; ++i) {
    const MatchResult exp =
        cases[i].expect_match ? MatchResult::Match : MatchResult::NoMatch;
    EXPECT_EQ(LIBC_NAMESPACE::regex::match_antimirov(
                  pool, roots[i], cases[i].in, cases[i].cflags),
              exp);
    MatchSpan sp{};
    EXPECT_EQ(LIBC_NAMESPACE::regex::match_span_antimirov(
                  pool, roots[i], revs[i], cases[i].in, sp, cases[i].cflags),
              exp);
    if (cases[i].expect_match) {
      EXPECT_EQ(sp.start, cases[i].exp_so);
      EXPECT_EQ(sp.end, cases[i].exp_eo);
    }
  }
}
