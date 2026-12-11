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
  out.has_prefix_byte =
      LIBC_NAMESPACE::regex::extract_prefix_byte(out.pool, *r, out.prefix_byte);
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

TEST(LlvmLibcRegexDfaCacheTest, SimdPrefilterAndInteriorSelfLoopAccel) {
  // Verify non-prefilterable patterns leave has_prefix_byte false.
  {
    RegexInternal anchored, cls, nullable, icase;
    ASSERT_TRUE(compile_internal("^hello", REG_EXTENDED, anchored));
    ASSERT_TRUE(compile_internal("[a-z]+", REG_EXTENDED, cls));
    ASSERT_TRUE(compile_internal("a*b", REG_EXTENDED, nullable));
    ASSERT_TRUE(compile_internal("hello", REG_EXTENDED | REG_ICASE, icase));
    EXPECT_FALSE(anchored.has_prefix_byte);
    EXPECT_FALSE(cls.has_prefix_byte);
    EXPECT_FALSE(nullable.has_prefix_byte);
    EXPECT_FALSE(icase.has_prefix_byte);
  }

  // 100 KB buffer tests: miss, start, middle, end, false-positive prefixes,
  // unaligned offsets, and short (< 16 B) inputs.
  static constexpr size_t BUF_LEN = 100 * 1024;
  LIBC_CONSTINIT static char hay[BUF_LEN + 1]{};
  for (size_t i = 0; i < BUF_LEN; ++i)
    hay[i] = '.';
  hay[BUF_LEN] = '\0';

  {
    RegexInternal ri;
    ASSERT_TRUE(compile_internal("needle_xyz", REG_EXTENDED, ri));
    EXPECT_TRUE(ri.has_prefix_byte);
    EXPECT_EQ(ri.prefix_byte, uint8_t('n'));

    MatchSpan sp{};
    // All-miss input hits warm read-only fast path even before DFACache is
    // allocated, avoiding RegexWriteGuard serialization and heap allocation.
    EXPECT_EQ(ri.dfa_cache.get(), nullptr);
    auto cold_miss =
        LIBC_NAMESPACE::regex::try_match_warm(ri, string_view(hay, BUF_LEN));
    ASSERT_TRUE(cold_miss.has_value());
    EXPECT_EQ(*cold_miss, MatchResult::NoMatch);
    auto cold_span_miss = LIBC_NAMESPACE::regex::try_match_span_warm(
        ri, string_view(hay, BUF_LEN), sp);
    ASSERT_TRUE(cold_span_miss.has_value());
    EXPECT_EQ(*cold_span_miss, MatchResult::NoMatch);
    EXPECT_EQ(ri.dfa_cache.get(), nullptr);

    // Full-buffer miss through normal match_span.
    EXPECT_EQ(
        LIBC_NAMESPACE::regex::match_span(ri, string_view(hay, BUF_LEN), sp),
        MatchResult::NoMatch);

    // False-positive 'n' prefixes scattered across buffer still report NoMatch
    // and keep SIMD skip active on cold return to start_off.
    hay[17] = 'n';
    hay[4099] = 'n';
    hay[BUF_LEN - 13] = 'n';
    EXPECT_EQ(
        LIBC_NAMESPACE::regex::match_span(ri, string_view(hay, BUF_LEN), sp),
        MatchResult::NoMatch);
    hay[17] = '.';
    hay[4099] = '.';
    hay[BUF_LEN - 13] = '.';

    // Place match at end, middle, and start (including unaligned slices).
    static constexpr char NEEDLE[] = "needle_xyz";
    auto place = [&](size_t off) {
      for (size_t i = 0; i < 10; ++i)
        hay[off + i] = NEEDLE[i];
    };
    auto clear = [&](size_t off) {
      for (size_t i = 0; i < 10; ++i)
        hay[off + i] = '.';
    };

    const size_t offsets[] = {BUF_LEN - 10, 50003, 0, 3};
    for (size_t off : offsets) {
      place(off);
      ASSERT_EQ(
          LIBC_NAMESPACE::regex::match_span(ri, string_view(hay, BUF_LEN), sp),
          MatchResult::Match);
      EXPECT_EQ(sp.start, off);
      EXPECT_EQ(sp.end, off + 10);
      // Warm read-only hit on unaligned slice starting at hay + 1.
      if (off >= 1) {
        ASSERT_EQ(LIBC_NAMESPACE::regex::match_span(
                      ri, string_view(hay + 1, BUF_LEN - 1), sp),
                  MatchResult::Match);
        EXPECT_EQ(sp.start, off - 1);
        EXPECT_EQ(sp.end, off + 9);
      }
      clear(off);
    }

    // Short (< 16 B) inputs.
    ASSERT_EQ(LIBC_NAMESPACE::regex::match_span(ri, "xxneedle_xyz!", sp),
              MatchResult::Match);
    EXPECT_EQ(sp.start, size_t(2));
    EXPECT_EQ(sp.end, size_t(12));
    EXPECT_EQ(LIBC_NAMESPACE::regex::match_span(ri, "needle_xy", sp),
              MatchResult::NoMatch);
  }

  // Interior self-looping DFA state acceleration (foo:[^:]*:bar and a.*c).
  {
    RegexInternal ri;
    ASSERT_TRUE(compile_internal("foo:[^:]*:bar", REG_EXTENDED, ri));
    MatchSpan sp{};
    // Warm up DFACache so the interior [^:]* state promotes to
    // SELF_LOOP_ACCEL_BIT (single exit byte ':').
    ASSERT_EQ(LIBC_NAMESPACE::regex::match_span(ri, "foo:abc:bar", sp),
              MatchResult::Match);
    EXPECT_EQ(sp.start, size_t(0));
    EXPECT_EQ(sp.end, size_t(11));

    // Place "foo:" near start and ":bar" near end of the 100 KB buffer.
    hay[100] = 'f';
    hay[101] = 'o';
    hay[102] = 'o';
    hay[103] = ':';
    hay[BUF_LEN - 10] = ':';
    hay[BUF_LEN - 9] = 'b';
    hay[BUF_LEN - 8] = 'a';
    hay[BUF_LEN - 7] = 'r';
    ASSERT_EQ(
        LIBC_NAMESPACE::regex::match_span(ri, string_view(hay, BUF_LEN), sp),
        MatchResult::Match);
    EXPECT_EQ(sp.start, size_t(100));
    EXPECT_EQ(sp.end, BUF_LEN - 6);
    auto warm = LIBC_NAMESPACE::regex::try_match_span_warm(
        ri, string_view(hay, BUF_LEN), sp);
    ASSERT_TRUE(warm.has_value());
    EXPECT_EQ(*warm, MatchResult::Match);
    EXPECT_EQ(sp.start, size_t(100));
    EXPECT_EQ(sp.end, BUF_LEN - 6);
    for (size_t k = 0; k < 4; ++k) {
      hay[100 + k] = '.';
      hay[BUF_LEN - 10 + k] = '.';
    }
  }

  // Unanchored single-byte self-loop acceleration (a.*c, a.*a, a.*\n under
  // REG_NEWLINE, ^foo:[^:]*:bar) and negative soundness checks (a(.*c|d)).
  {
    RegexInternal ri;
    ASSERT_TRUE(compile_internal("a.*c", REG_EXTENDED, ri));
    MatchSpan sp{};
    ASSERT_EQ(LIBC_NAMESPACE::regex::match_span(ri, "xxabbbcyy", sp),
              MatchResult::Match);
    EXPECT_EQ(sp.start, size_t(2));
    EXPECT_EQ(sp.end, size_t(7));
    ASSERT_NE(ri.dfa_cache.get(), nullptr);
    const uint16_t start_t =
        ri.dfa_cache->lookup(ri.root, DFACache::Mode::UnanchoredFwd);
    ASSERT_NE(start_t, DFACache::UNCOMPUTED);
    const uint16_t after_a =
        ri.dfa_cache->step(start_t & DFACache::OFFSET_MASK, 'a');
    EXPECT_NE(static_cast<uint16_t>(after_a & DFACache::SELF_LOOP_ACCEL_BIT),
              uint16_t(0));
    EXPECT_EQ(ri.dfa_cache->accel_exit_byte_at(after_a & DFACache::OFFSET_MASK),
              uint8_t('c'));
  }
  {
    RegexInternal ri;
    ASSERT_TRUE(compile_internal("a.*a", REG_EXTENDED, ri));
    MatchSpan sp{};
    ASSERT_EQ(LIBC_NAMESPACE::regex::match_span(ri, "zzabbbayy", sp),
              MatchResult::Match);
    EXPECT_EQ(sp.start, size_t(2));
    EXPECT_EQ(sp.end, size_t(7));
    EXPECT_EQ(LIBC_NAMESPACE::regex::match_span(ri, "zzabbb", sp),
              MatchResult::NoMatch);
  }
  {
    RegexInternal ri;
    ASSERT_TRUE(compile_internal("^foo:[^:]*:bar", REG_EXTENDED, ri));
    MatchSpan sp{};
    ASSERT_EQ(LIBC_NAMESPACE::regex::match_span(ri, "foo:xyzxyz:bar!", sp),
              MatchResult::Match);
    EXPECT_EQ(sp.start, size_t(0));
    EXPECT_EQ(sp.end, size_t(14));
    EXPECT_EQ(LIBC_NAMESPACE::regex::match_span(ri, "xfoo:xyz:bar", sp),
              MatchResult::NoMatch);
  }
  {
    RegexInternal ri;
    ASSERT_TRUE(compile_internal("a.*\n", REG_EXTENDED | REG_NEWLINE, ri));
    MatchSpan sp{};
    ASSERT_EQ(LIBC_NAMESPACE::regex::match_span(ri, "xxabbb\nyy", sp),
              MatchResult::Match);
    EXPECT_EQ(sp.start, size_t(2));
    EXPECT_EQ(sp.end, size_t(7));
  }
  {
    RegexInternal ri;
    ASSERT_TRUE(compile_internal("a(.*c|d)", REG_EXTENDED, ri));
    MatchSpan sp{};
    ASSERT_EQ(LIBC_NAMESPACE::regex::match_span(ri, "xxad", sp),
              MatchResult::Match);
    EXPECT_EQ(sp.start, size_t(2));
    EXPECT_EQ(sp.end, size_t(4));
    ASSERT_EQ(LIBC_NAMESPACE::regex::match_span(ri, "xxabbbcyy", sp),
              MatchResult::Match);
    EXPECT_EQ(sp.start, size_t(2));
    EXPECT_EQ(sp.end, size_t(7));
  }
  // Negative SELF_LOOP_ACCEL_BIT checks: REG_ICASE (two exit bytes 'c'/'C')
  // and anchored suffix a.*c$ across dfa_slice.end.
  {
    RegexInternal ri;
    ASSERT_TRUE(compile_internal("a.*c", REG_EXTENDED | REG_ICASE, ri));
    MatchSpan sp{};
    ASSERT_EQ(LIBC_NAMESPACE::regex::match_span(ri, "xxAbbbCyy", sp),
              MatchResult::Match);
    EXPECT_EQ(sp.start, size_t(2));
    EXPECT_EQ(sp.end, size_t(7));
    ASSERT_NE(ri.dfa_cache.get(), nullptr);
    const uint16_t start_t =
        ri.dfa_cache->lookup(ri.root, DFACache::Mode::UnanchoredFwd);
    ASSERT_NE(start_t, DFACache::UNCOMPUTED);
    const uint16_t after_a =
        ri.dfa_cache->step(start_t & DFACache::OFFSET_MASK, 'a');
    EXPECT_EQ(static_cast<uint16_t>(after_a & DFACache::SELF_LOOP_ACCEL_BIT),
              uint16_t(0));
  }
  {
    RegexInternal ri;
    ASSERT_TRUE(compile_internal("a.*c$", REG_EXTENDED, ri));
    MatchSpan sp{};
    EXPECT_EQ(LIBC_NAMESPACE::regex::match_span(ri, "xxabbbcyy", sp),
              MatchResult::NoMatch);
    ASSERT_EQ(LIBC_NAMESPACE::regex::match_span(ri, "xxabbbc", sp),
              MatchResult::Match);
    EXPECT_EQ(sp.start, size_t(2));
    EXPECT_EQ(sp.end, size_t(7));
  }
}

TEST(LlvmLibcRegexDfaCacheTest, ByteSetLimitFallbackAndGen1Flush) {
  using LIBC_NAMESPACE::regex::ByteSet;
  using LIBC_NAMESPACE::regex::ExprPool;
  using LIBC_NAMESPACE::regex::reverse_expr;

  auto make_bs3 = [](uint8_t a, uint8_t b, uint8_t c) {
    ByteSet bs;
    bs.set(a);
    bs.set(b);
    bs.set(c);
    return bs;
  };

  // Case 1: Gen-0 fills all 1,024 MAX_BYTE_SETS slots (1,022 chained behind
  // 'z' plus a([012]|[034])).  Differentiating 'a' attempts to merge [012] and
  // [034] into a 1,025th ByteSet; handle_pool_error() must fall back to the
  // lock-free Antimirov NFA instead of returning REG_ESPACE.
  {
    RegexInternal ri;
    auto lit_z = ri.pool.make_lit('z');
    auto lit_a = ri.pool.make_lit('a');
    ASSERT_TRUE(lit_z.has_value() && lit_a.has_value());
    ExprId chain = LIBC_NAMESPACE::regex::EMPTY_STR_ID;
    for (size_t i = 0; i < ExprPool::MAX_BYTE_SETS - 2; ++i) {
      auto bsid = ri.pool.make_byte_set(make_bs3(
          static_cast<uint8_t>(1 + (i % 45)),
          static_cast<uint8_t>(128 + (i / 45)), static_cast<uint8_t>(250)));
      ASSERT_TRUE(bsid.has_value());
      auto c = ri.pool.make_concat(*bsid, chain);
      ASSERT_TRUE(c.has_value());
      chain = *c;
    }
    auto dead_branch = ri.pool.make_concat(*lit_z, chain);
    auto b1 = ri.pool.make_byte_set(make_bs3('0', '1', '2'));
    auto b2 = ri.pool.make_byte_set(make_bs3('0', '3', '4'));
    ASSERT_TRUE(dead_branch.has_value() && b1.has_value() && b2.has_value());
    auto ab1 = ri.pool.make_concat(*lit_a, *b1);
    auto ab2 = ri.pool.make_concat(*lit_a, *b2);
    ASSERT_TRUE(ab1.has_value() && ab2.has_value());
    auto live = ri.pool.make_alt(*ab1, *ab2);
    ASSERT_TRUE(live.has_value());
    auto root = ri.pool.make_alt(*dead_branch, *live);
    ASSERT_TRUE(root.has_value());

    EXPECT_EQ(ri.pool.num_byte_sets(), ExprPool::MAX_BYTE_SETS);
    ri.pool.grant_reverse_allowance();
    auto rev = reverse_expr(*root, ri.pool);
    ASSERT_TRUE(rev.has_value());
    ASSERT_TRUE(ri.pool.freeze_compile_generation());
    ri.root = *root;
    ri.reversed_root = *rev;

    MatchSpan sp{};
    EXPECT_EQ(ri.antimirov_fwd.get(), nullptr);
    EXPECT_EQ(ri.antimirov_rev.get(), nullptr);
    ASSERT_EQ(LIBC_NAMESPACE::regex::match_span(ri, "xxa0yy", sp),
              MatchResult::Match);
    EXPECT_EQ(sp.start, size_t(2));
    EXPECT_EQ(sp.end, size_t(4));
    auto *cached_fwd = ri.antimirov_fwd.get();
    auto *cached_rev = ri.antimirov_rev.get();
    ASSERT_NE(cached_fwd, nullptr);
    ASSERT_NE(cached_rev, nullptr);
    EXPECT_EQ(LIBC_NAMESPACE::regex::match_span(ri, "xxaZyy", sp),
              MatchResult::NoMatch);
    EXPECT_EQ(ri.antimirov_fwd.get(), cached_fwd);
    EXPECT_EQ(ri.antimirov_rev.get(), cached_rev);
  }

  // Case 2: Gen-0 fills 1,023 ByteSets (1,019 chained behind 'z' plus
  // a([129]|[349]) | b([569]|[789])).  Stepping across 'a' creates 1 Gen-1
  // ByteSet (reaching 1,024), 'x' makes it dead, and stepping across 'b'
  // triggers handle_pool_error() -> flush_runtime_generation() to reclaim the
  // dead Gen-1 ByteSet and continue matching cleanly.
  {
    RegexInternal ri;
    auto lit_z = ri.pool.make_lit('z');
    auto lit_a = ri.pool.make_lit('a');
    auto lit_b = ri.pool.make_lit('b');
    ASSERT_TRUE(lit_z.has_value() && lit_a.has_value() && lit_b.has_value());
    ExprId chain = LIBC_NAMESPACE::regex::EMPTY_STR_ID;
    for (size_t i = 0; i < ExprPool::MAX_BYTE_SETS - 5; ++i) {
      auto bsid = ri.pool.make_byte_set(make_bs3(
          static_cast<uint8_t>(1 + (i % 45)),
          static_cast<uint8_t>(128 + (i / 45)), static_cast<uint8_t>(250)));
      ASSERT_TRUE(bsid.has_value());
      auto c = ri.pool.make_concat(*bsid, chain);
      ASSERT_TRUE(c.has_value());
      chain = *c;
    }
    auto dead_branch = ri.pool.make_concat(*lit_z, chain);
    auto a1 = ri.pool.make_byte_set(make_bs3('1', '2', '9'));
    auto a2 = ri.pool.make_byte_set(make_bs3('3', '4', '9'));
    auto b1 = ri.pool.make_byte_set(make_bs3('5', '6', '9'));
    auto b2 = ri.pool.make_byte_set(make_bs3('7', '8', '9'));
    ASSERT_TRUE(dead_branch.has_value() && a1.has_value() && a2.has_value() &&
                b1.has_value() && b2.has_value());
    auto ca1 = ri.pool.make_concat(*lit_a, *a1);
    auto ca2 = ri.pool.make_concat(*lit_a, *a2);
    auto cb1 = ri.pool.make_concat(*lit_b, *b1);
    auto cb2 = ri.pool.make_concat(*lit_b, *b2);
    ASSERT_TRUE(ca1.has_value() && ca2.has_value() && cb1.has_value() &&
                cb2.has_value());
    auto aa = ri.pool.make_alt(*ca1, *ca2);
    auto bb = ri.pool.make_alt(*cb1, *cb2);
    ASSERT_TRUE(aa.has_value() && bb.has_value());
    auto live = ri.pool.make_alt(*aa, *bb);
    ASSERT_TRUE(live.has_value());
    auto root = ri.pool.make_alt(*dead_branch, *live);
    ASSERT_TRUE(root.has_value());

    EXPECT_EQ(ri.pool.num_byte_sets(), ExprPool::MAX_BYTE_SETS - 1);
    ri.pool.grant_reverse_allowance();
    auto rev = reverse_expr(*root, ri.pool);
    ASSERT_TRUE(rev.has_value());
    ASSERT_TRUE(ri.pool.freeze_compile_generation());
    ri.root = *root;
    ri.reversed_root = *rev;

    MatchSpan sp{};
    ASSERT_EQ(LIBC_NAMESPACE::regex::match_span(ri, "xxaxb8yy", sp),
              MatchResult::Match);
    EXPECT_EQ(sp.start, size_t(4));
    EXPECT_EQ(sp.end, size_t(6));
    EXPECT_EQ(ri.pool.num_byte_sets(), ExprPool::MAX_BYTE_SETS);
  }
}

TEST(LlvmLibcRegexDfaCacheTest, AnchoredWarmHitA255StabilityAndMaxCells) {
  // White-box check: ^foo$ hits try_match_warm() after one cold call.
  {
    RegexInternal ri;
    ASSERT_TRUE(compile_internal("^foo$", REG_EXTENDED | REG_NOSUB, ri));
    ASSERT_EQ(LIBC_NAMESPACE::regex::match(ri, "foo"), MatchResult::Match);
    ASSERT_NE(ri.dfa_cache.get(), nullptr);
    auto warm = LIBC_NAMESPACE::regex::try_match_warm(ri, "foo");
    ASSERT_TRUE(warm.has_value());
    EXPECT_EQ(*warm, MatchResult::Match);
    ASSERT_EQ(LIBC_NAMESPACE::regex::match(ri, "foo", REG_NOTBOL),
              MatchResult::NoMatch);
    auto warm_notbol =
        LIBC_NAMESPACE::regex::try_match_warm(ri, "foo", REG_NOTBOL);
    ASSERT_TRUE(warm_notbol.has_value());
    EXPECT_EQ(*warm_notbol, MatchResult::NoMatch);
  }

  // White-box check: ^a{255}$ stays warm without evicting/flushing DFACache.
  {
    RegexInternal ri;
    ASSERT_TRUE(compile_internal("^a{255}$", REG_EXTENDED | REG_NOSUB, ri));
    char buf[256];
    for (size_t i = 0; i < 255; ++i)
      buf[i] = 'a';
    buf[255] = '\0';
    ASSERT_EQ(LIBC_NAMESPACE::regex::match(ri, buf), MatchResult::Match);
    ASSERT_NE(ri.dfa_cache.get(), nullptr);
    const uint32_t gen_after_cold = ri.dfa_cache->generation();
    for (int i = 0; i < 4; ++i) {
      auto warm = LIBC_NAMESPACE::regex::try_match_warm(ri, buf);
      ASSERT_TRUE(warm.has_value());
      EXPECT_EQ(*warm, MatchResult::Match);
    }
    EXPECT_EQ(ri.dfa_cache->generation(), gen_after_cold);
  }

  // Reduced max_cells budget (including max_states < 2 rejection and retry).
  {
    RegexInternal ri;
    ASSERT_TRUE(compile_internal("abc", REG_EXTENDED | REG_NOSUB, ri));
    DFACache cache;
    // 4 classes ('a','b','c',other): max_cells = 4 yields max_states = 1 < 2.
    EXPECT_FALSE(cache.init(ri.pool, ri.cflags, /*max_cells=*/4));
    EXPECT_FALSE(cache.is_initialized());
    // Retry with valid reduced budget (max_cells = 16 -> max_states = 4).
    ASSERT_TRUE(cache.init(ri.pool, ri.cflags, /*max_cells=*/16));
    EXPECT_TRUE(cache.is_initialized());
  }
}
