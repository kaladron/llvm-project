//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Unit tests for regex AST expressions and pool.
///
//===----------------------------------------------------------------------===//
#include "hdr/regex_macros.h"
#include "src/__support/error_or.h"
#include "src/__support/regex/regex_ast.h"
#include "src/__support/regex/regex_expr_pool.h"
#include "test/UnitTest/Test.h"
#include "test/src/__support/regex/expr_builder.h"

using LIBC_NAMESPACE::regex::ANCHOR_BOL;
using LIBC_NAMESPACE::regex::ANCHOR_BOW;
using LIBC_NAMESPACE::regex::ANCHOR_EOL;
using LIBC_NAMESPACE::regex::ANCHOR_EOW;
using LIBC_NAMESPACE::regex::ANCHOR_NONE;
using LIBC_NAMESPACE::regex::ByteSet;
using LIBC_NAMESPACE::regex::EMPTY_SET_ID;
using LIBC_NAMESPACE::regex::EMPTY_STR_ID;
using LIBC_NAMESPACE::regex::Expr;
using LIBC_NAMESPACE::regex::ExprId;
using LIBC_NAMESPACE::regex::ExprKind;
using LIBC_NAMESPACE::regex::ExprPool;
using LIBC_NAMESPACE::regex::INVALID_EXPR_ID;
using LIBC_NAMESPACE::regex::NULLABLE_NEVER;
using LIBC_NAMESPACE::regex::REPEAT_INF;
using LIBC_NAMESPACE::testing::ExprBuilder;

TEST(LlvmLibcRegexExprTest, Interning) {
  ExprBuilder b;
  EXPECT_EQ(sizeof(Expr), size_t(16));
  EXPECT_EQ(b.raw().allocated_bytes(), size_t(0));
  const ExprId lit_a = b.lit('a');
  // Hash-consing: same literal should return the same ExprId.
  EXPECT_EQ(lit_a, b.lit('a'));
  EXPECT_NE(lit_a, b.lit('b'));

  auto bad_anchor = b.raw().make_anchor(ANCHOR_NONE);
  ASSERT_FALSE(bad_anchor.has_value());
  EXPECT_EQ(bad_anchor.error(), REG_BADPAT);

  const ExprId bol = b.anchor(ANCHOR_BOL);
  const ExprId eol = b.anchor(ANCHOR_EOL);
  EXPECT_EQ(bol, b.anchor(ANCHOR_BOL));
  EXPECT_NE(bol, eol);
  EXPECT_FALSE(b.is_nullable(bol, ANCHOR_NONE));
  EXPECT_TRUE(b.is_nullable(bol, ANCHOR_BOL));

  const ExprId empty_set = ExprBuilder::unwrap(b.raw().empty_set());
  EXPECT_EQ(empty_set, ExprBuilder::unwrap(b.raw().empty_set()));
  EXPECT_FALSE(b.is_nullable(empty_set, ANCHOR_NONE));

  const ExprId empty_str = ExprBuilder::unwrap(b.raw().empty_str());
  EXPECT_EQ(empty_str, ExprBuilder::unwrap(b.raw().empty_str()));
  EXPECT_TRUE(b.is_nullable(empty_str, ANCHOR_NONE));
  EXPECT_LE(b.raw().allocated_bytes(), size_t(1024));
}

TEST(LlvmLibcRegexExprTest, RecursiveInterning) {
  ExprBuilder b;
  const ExprId lit_a = b.lit('a');
  const ExprId lit_b = b.lit('b');
  const ExprId lit_c = b.lit('c');

  // Create (a · b) | c twice and confirm hash-consing deduplicates both.
  const ExprId concat1 = b.cat(lit_a, lit_b);
  const ExprId alt1 = b.alt(concat1, lit_c);
  const ExprId concat2 = b.cat(lit_a, lit_b);
  const ExprId alt2 = b.alt(concat2, lit_c);

  EXPECT_EQ(alt1, alt2);
  EXPECT_EQ(concat1, concat2);
}

TEST(LlvmLibcRegexExprTest, ByteSetNormalizationAndDeduplication) {
  ExprBuilder b;
  // 0-bit, 1-bit, and 2-bit ByteSets simplify to EmptySet, Literal, and 2-byte
  // Literal without allocating a ByteSet slot.
  ByteSet bs;
  EXPECT_EQ(b.byte_set(bs), EMPTY_SET_ID);
  bs.set(static_cast<uint8_t>('x'));
  EXPECT_EQ(b.byte_set(bs), b.lit('x'));
  bs.set(static_cast<uint8_t>('a'));
  EXPECT_EQ(b.byte_set(bs), b.case_lit('a', 'x'));
  EXPECT_EQ(b.case_lit('x', 'a'), b.case_lit('a', 'x'));
  EXPECT_EQ(b.case_lit('a', 'a'), b.lit('a'));
  EXPECT_EQ(b.raw().num_byte_sets(), size_t(0));

  // 3+ bit ByteSet allocates and deduplicates across identical sets.
  bs.set(static_cast<uint8_t>('z'));
  const ExprId bs1 = b.byte_set(bs);
  const ExprId bs2 = b.byte_set(bs);
  EXPECT_EQ(bs1, bs2);
  EXPECT_EQ(b.raw().num_byte_sets(), size_t(1));
  EXPECT_TRUE(b.raw().get_byte_set(0) == bs);
  EXPECT_LE(b.raw().allocated_bytes(), size_t(1024));

  // Grow past INITIAL_BYTE_SETS_CAPACITY (4).
  for (uint8_t i = 0; i < 5; ++i) {
    ByteSet multi;
    multi.set(i);
    multi.set(static_cast<uint8_t>(i + 10));
    multi.set(static_cast<uint8_t>(i + 20));
    ASSERT_NE(b.byte_set(multi), INVALID_EXPR_ID);
  }
  EXPECT_EQ(b.raw().num_byte_sets(), size_t(6));
  EXPECT_TRUE(Expr::make_byte_set(0) == Expr::make_byte_set(0));
  EXPECT_FALSE(Expr::make_byte_set(0) == Expr::make_byte_set(1));

  // Single-byte char-matcher alternations collapse into a single Literal or
  // ByteSet node regardless of operand order.
  EXPECT_EQ(b.alt(b.lit('a'), b.lit('x')), b.case_lit('a', 'x'));
  EXPECT_EQ(b.alt(b.lit('x'), b.lit('a')), b.case_lit('a', 'x'));
  EXPECT_EQ(b.alt(b.lit('a'), b.lit('x'), b.lit('z')), bs1);
  EXPECT_EQ(b.alt(b.lit('z'), b.case_lit('a', 'x')), bs1);
}

TEST(LlvmLibcRegexExprTest, AlgebraicIdentitiesConcat) {
  ExprBuilder b;
  const ExprId lit_a = b.lit('a');
  const ExprId lit_b = b.lit('b');
  const ExprId lit_c = b.lit('c');

  // Invalid IDs return REG_BADPAT.
  auto bad_left = b.raw().make_concat(INVALID_EXPR_ID, lit_a);
  ASSERT_FALSE(bad_left.has_value());
  EXPECT_EQ(bad_left.error(), REG_BADPAT);
  auto bad_right = b.raw().make_concat(lit_a, INVALID_EXPR_ID);
  ASSERT_FALSE(bad_right.has_value());
  EXPECT_EQ(bad_right.error(), REG_BADPAT);

  // Identity shortcuts on a freshly constructed pool still initialize storage
  // so the returned ExprId is safely dereferenceable via get().
  ExprBuilder fresh_concat;
  const ExprId fresh_concat_id = fresh_concat.cat(EMPTY_STR_ID, EMPTY_STR_ID);
  EXPECT_EQ(fresh_concat_id, EMPTY_STR_ID);
  EXPECT_EQ(fresh_concat.get(fresh_concat_id).kind, ExprKind::EmptyStr);

  // (Ø · R) or (R · Ø) => Ø
  EXPECT_EQ(b.cat(EMPTY_SET_ID, lit_a), EMPTY_SET_ID);
  EXPECT_EQ(b.cat(lit_a, EMPTY_SET_ID), EMPTY_SET_ID);

  // (ε · R) or (R · ε) => R
  EXPECT_EQ(b.cat(EMPTY_STR_ID, lit_a), lit_a);
  EXPECT_EQ(b.cat(lit_a, EMPTY_STR_ID), lit_a);

  // Right-associativity: (a · b) · c == a · (b · c).
  EXPECT_EQ(b.cat(b.cat(lit_a, lit_b), lit_c),
            b.cat(lit_a, b.cat(lit_b, lit_c)));

  // Nullability of (L · R) requires both L and R to be nullable.
  const ExprId opt_a = b.alt(lit_a, EMPTY_STR_ID);
  const ExprId opt_b = b.alt(lit_b, EMPTY_STR_ID);
  EXPECT_FALSE(b.is_nullable(b.cat(lit_a, opt_b)));
  EXPECT_FALSE(b.is_nullable(b.cat(opt_a, lit_b)));
  EXPECT_TRUE(b.is_nullable(b.cat(opt_a, opt_b)));

  // Expr::operator== structural comparisons across kinds, literals, and binary
  // children.
  EXPECT_FALSE(Expr::make_empty_set() == Expr::make_literal('a'));
  EXPECT_FALSE(Expr::make_literal('a') == Expr::make_literal('b'));
  EXPECT_FALSE(
      Expr::make_concat(lit_a, lit_b, NULLABLE_NEVER, false, false, 1) ==
      Expr::make_concat(lit_a, opt_b, NULLABLE_NEVER, false, false, 1));
  EXPECT_FALSE(
      Expr::make_concat(lit_a, lit_b, NULLABLE_NEVER, false, false, 1) ==
      Expr::make_concat(lit_b, lit_b, NULLABLE_NEVER, false, false, 1));
}

TEST(LlvmLibcRegexExprTest, AlgebraicIdentitiesAltAndStar) {
  ExprBuilder b;
  const ExprId lit_a = b.lit('a');
  const ExprId lit_b = b.lit('b');
  const ExprId lit_c = b.lit('c');

  // Invalid IDs return REG_BADPAT.
  auto bad_left = b.raw().make_alt(INVALID_EXPR_ID, lit_a);
  ASSERT_FALSE(bad_left.has_value());
  EXPECT_EQ(bad_left.error(), REG_BADPAT);
  auto bad_right = b.raw().make_alt(lit_a, INVALID_EXPR_ID);
  ASSERT_FALSE(bad_right.has_value());
  EXPECT_EQ(bad_right.error(), REG_BADPAT);

  // Identity and idempotency shortcuts on a freshly constructed pool still
  // initialize storage so the returned ExprId is safely dereferenceable.
  {
    ExprBuilder fresh_alt;
    EXPECT_EQ(fresh_alt.alt(EMPTY_STR_ID, EMPTY_SET_ID), EMPTY_STR_ID);
    EXPECT_EQ(fresh_alt.get(EMPTY_STR_ID).kind, ExprKind::EmptyStr);
  }
  {
    ExprBuilder fresh_alt_lhs;
    EXPECT_EQ(fresh_alt_lhs.alt(EMPTY_SET_ID, EMPTY_STR_ID), EMPTY_STR_ID);
    EXPECT_EQ(fresh_alt_lhs.get(EMPTY_STR_ID).kind, ExprKind::EmptyStr);
  }
  {
    ExprBuilder fresh_idem;
    EXPECT_EQ(fresh_idem.alt(EMPTY_STR_ID, EMPTY_STR_ID), EMPTY_STR_ID);
    EXPECT_EQ(fresh_idem.get(EMPTY_STR_ID).kind, ExprKind::EmptyStr);
  }

  // (Ø | R) or (R | Ø) => R
  EXPECT_EQ(b.alt(EMPTY_SET_ID, lit_a), lit_a);
  EXPECT_EQ(b.alt(lit_a, EMPTY_SET_ID), lit_a);

  // (R | R) => R (Idempotency)
  EXPECT_EQ(b.alt(lit_a, lit_a), lit_a);

  // (A | B) == (B | A) (Commutativity)
  const ExprId ab = b.alt(lit_a, lit_b);
  EXPECT_EQ(ab, b.alt(lit_b, lit_a));

  // Canonical right-associated sorted deduplication across 3-way alternations.
  const ExprId bc = b.alt(lit_b, lit_c);
  const ExprId ac = b.alt(lit_a, lit_c);
  const ExprId abc = b.alt(lit_a, bc);
  EXPECT_EQ(b.alt(ab, lit_c), abc);
  EXPECT_EQ(b.alt(lit_c, ab), abc);
  EXPECT_EQ(b.alt(ac, lit_b), abc);
  EXPECT_EQ(b.alt(ab, bc), abc);
  EXPECT_EQ(b.alt(abc, lit_b), abc);

  // Nullability of (L | R) when L is non-nullable and R (with higher ExprId) is
  // nullable.
  const ExprId opt_b = b.alt(lit_b, EMPTY_STR_ID);
  const ExprId opt_bb = b.cat(opt_b, opt_b);
  EXPECT_TRUE(b.is_nullable(b.alt(lit_a, opt_bb)));

  // Star identities: INVALID_EXPR_ID, Ø* => ε, ε* => ε, and (R*)* => R*.
  auto bad_star = b.raw().make_star(INVALID_EXPR_ID);
  ASSERT_FALSE(bad_star.has_value());
  EXPECT_EQ(bad_star.error(), REG_BADPAT);
  EXPECT_EQ(b.star(EMPTY_SET_ID), EMPTY_STR_ID);
  EXPECT_EQ(b.star(EMPTY_STR_ID), EMPTY_STR_ID);

  const ExprId star_a = b.star(lit_a);
  EXPECT_EQ(b.star(star_a), star_a);
  EXPECT_TRUE(b.is_nullable(star_a));
  EXPECT_TRUE(Expr::make_star(lit_a, 1) == Expr::make_star(lit_a, 1));
  EXPECT_FALSE(Expr::make_star(lit_a, 1) == Expr::make_star(lit_b, 1));

  // Repeat identities and interval coalescing in make_alt.
  const ExprId plus_a = b.rep(lit_a, 1, REPEAT_INF);
  auto bad_rep_id = b.raw().make_repeat(INVALID_EXPR_ID, 1, 2);
  auto bad_rep_range = b.raw().make_repeat(lit_a, 3, 2);
  auto bad_rep_inf = b.raw().make_repeat(lit_a, REPEAT_INF, REPEAT_INF);
  ASSERT_FALSE(bad_rep_id.has_value());
  ASSERT_FALSE(bad_rep_range.has_value());
  ASSERT_FALSE(bad_rep_inf.has_value());
  EXPECT_EQ(bad_rep_id.error(), REG_BADPAT);
  EXPECT_EQ(bad_rep_range.error(), REG_BADPAT);
  EXPECT_EQ(bad_rep_inf.error(), REG_BADPAT);
  EXPECT_EQ(b.rep(lit_a, 0, 0), EMPTY_STR_ID);
  EXPECT_EQ(b.rep(EMPTY_STR_ID, 2, 4), EMPTY_STR_ID);
  EXPECT_EQ(b.rep(EMPTY_SET_ID, 0, 3), EMPTY_STR_ID);
  EXPECT_EQ(b.rep(EMPTY_SET_ID, 1, 3), EMPTY_SET_ID);
  EXPECT_EQ(b.rep(lit_a, 1, 1), lit_a);
  EXPECT_EQ(b.rep(lit_a, 0, REPEAT_INF), star_a);
  EXPECT_EQ(b.rep(star_a, 2, 4), star_a);
  EXPECT_EQ(b.star(plus_a), star_a);
  EXPECT_EQ(b.rep(plus_a, 0, 3), star_a);
  EXPECT_EQ(b.rep(plus_a, 1, 5), plus_a);
  EXPECT_EQ(b.rep(plus_a, 1, REPEAT_INF), plus_a);
  EXPECT_EQ(b.rep(plus_a, 2, 5), b.rep(lit_a, 2, REPEAT_INF));

  const ExprId rep_0_3 = b.rep(lit_a, 0, 3);
  const ExprId rep_1_3 = b.rep(lit_a, 1, 3);
  const ExprId rep_2_3 = b.rep(lit_a, 2, 3);
  const ExprId rep_3_4 = b.rep(lit_a, 3, 4);
  const ExprId rep_4_5 = b.rep(lit_a, 4, 5);
  const ExprId rep_5_6 = b.rep(lit_a, 5, 6);
  const ExprId rep_1_2 = b.rep(lit_a, 1, 2);
  const ExprId rep_1_6 = b.rep(lit_a, 1, 6);
  const ExprId rep_2_5 = b.rep(lit_a, 2, 5);
  EXPECT_EQ(b.alt(rep_2_3, rep_4_5), rep_2_5);
  EXPECT_EQ(b.alt(lit_a, rep_2_3), rep_1_3);
  EXPECT_EQ(b.alt(EMPTY_STR_ID, plus_a), star_a);
  EXPECT_EQ(b.alt(b.rep(lit_a, 2, REPEAT_INF), star_a), star_a);
  EXPECT_EQ(b.alt(b.cat(rep_2_3, lit_b), b.cat(rep_4_5, lit_b)),
            b.cat(rep_2_5, lit_b));
  EXPECT_EQ(b.alt(b.cat(lit_b, rep_2_3), b.cat(lit_b, rep_4_5)),
            b.cat(lit_b, rep_2_5));
  // Shared-suffix Concat(X, S) | S and shared-prefix Concat(P, X) | P in both
  // argument orders.
  EXPECT_EQ(b.alt(b.cat(rep_1_3, lit_b), lit_b), b.cat(rep_0_3, lit_b));
  EXPECT_EQ(b.alt(lit_b, b.cat(rep_1_3, lit_b)), b.cat(rep_0_3, lit_b));
  EXPECT_EQ(b.alt(b.cat(lit_b, rep_1_3), lit_b), b.cat(lit_b, rep_0_3));
  EXPECT_EQ(b.alt(lit_b, b.cat(lit_b, rep_1_3)), b.cat(lit_b, rep_0_3));
  // Nested Repeat(R, 2, 3) | R coalesces symmetrically when R is a Repeat node.
  const ExprId nested_rep_2_3 = b.rep(rep_1_2, 2, 3);
  const ExprId nested_rep_1_3 = b.rep(rep_1_2, 1, 3);
  EXPECT_EQ(b.alt(rep_1_2, nested_rep_2_3), nested_rep_1_3);
  EXPECT_EQ(b.alt(nested_rep_2_3, rep_1_2), nested_rep_1_3);
  // Out-of-order 3-way interval bridging and 2-spine merges preserve
  // commutativity and associativity.
  EXPECT_EQ(b.alt(b.alt(rep_1_2, rep_5_6), rep_3_4), rep_1_6);
  EXPECT_EQ(b.alt(rep_3_4, b.alt(rep_1_2, rep_5_6)), rep_1_6);
  const ExprId spine_empty_2_3 = b.alt(EMPTY_STR_ID, rep_2_3);
  const ExprId spine_empty_1 = b.alt(EMPTY_STR_ID, lit_a);
  EXPECT_EQ(b.alt(spine_empty_2_3, spine_empty_1), rep_0_3);
  EXPECT_EQ(b.alt(spine_empty_1, spine_empty_2_3), rep_0_3);
  const ExprId spine_a = b.alt(lit_c, rep_1_2);
  const ExprId spine_b = b.alt(lit_b, rep_3_4);
  EXPECT_EQ(b.alt(spine_a, spine_b), b.alt(spine_b, spine_a));
  EXPECT_EQ(b.alt(b.alt(rep_2_3, lit_c), rep_4_5),
            b.alt(rep_2_3, b.alt(lit_c, rep_4_5)));
  const ExprId merged = b.alt(b.alt(lit_c, rep_2_3), rep_1_2);
  EXPECT_EQ(merged, b.alt(lit_c, rep_1_3));
  EXPECT_LT(b.get(merged).bin.left, b.get(merged).bin.right);
  EXPECT_TRUE(b.is_nullable(b.rep(lit_a, 0, 2)));
  EXPECT_FALSE(b.is_nullable(rep_2_3));
  EXPECT_TRUE(Expr::make_repeat(lit_a, 2, 3, NULLABLE_NEVER, false, 1) ==
              Expr::make_repeat(lit_a, 2, 3, NULLABLE_NEVER, false, 1));
  EXPECT_FALSE(Expr::make_repeat(lit_a, 2, 3, NULLABLE_NEVER, false, 1) ==
               Expr::make_repeat(lit_a, 2, 4, NULLABLE_NEVER, false, 1));
}

TEST(LlvmLibcRegexExprTest, HermeticHundredPools) {
  for (size_t i = 0; i < 100; ++i) {
    ExprBuilder b;
    const ExprId ab = b.cat(b.lit('a'), b.lit('b'));
    EXPECT_NE(ab, INVALID_EXPR_ID);
    EXPECT_LE(b.raw().allocated_bytes(), size_t(1024));
  }
}

TEST(LlvmLibcRegexExprTest, MemoryLimits) {
  ExprPool pool;
  // Verify that the pool correctly enforces MAX_NODE_LIMIT (10000 nodes).
  // EmptySet (1), EmptyStr (2), and 'a' (3) occupy the first 3 slots.
  const ExprId lit_a = ExprBuilder::unwrap(pool.make_lit('a'));
  ExprId current = lit_a;
  ExprId chain_24 = INVALID_EXPR_ID;
  ExprId alt_even = EMPTY_SET_ID;
  ExprId alt_odd = EMPTY_SET_ID;
  for (size_t i = 0; pool.size() < ExprPool::MAX_NODE_LIMIT; ++i) {
    auto next = pool.make_concat(lit_a, current);
    ASSERT_TRUE(next.has_value());
    current = *next;
    if (i == 23)
      chain_24 = current;
    // Build two 20-branch Alt spines (spilling ReverseExprIdStack past 16)
    // before filling the remaining pool slots.
    if (i < 40) {
      ExprId &target = (i % 2 == 0) ? alt_even : alt_odd;
      auto alt_next = pool.make_alt(target, current);
      ASSERT_TRUE(alt_next.has_value());
      target = *alt_next;
    }
  }

  // Next one should fail, including when flattening or merging chains/spines
  // that spill ReverseExprIdStack past its 16-element inline block.
  auto fail = pool.make_concat(lit_a, current);
  ASSERT_FALSE(fail.has_value());
  EXPECT_EQ(fail.error(), REG_ESPACE);
  auto spilled_fail = pool.make_concat(chain_24, current);
  ASSERT_FALSE(spilled_fail.has_value());
  EXPECT_EQ(spilled_fail.error(), REG_ESPACE);
  auto alt_insert_fail = pool.make_alt(current, alt_even);
  ASSERT_FALSE(alt_insert_fail.has_value());
  EXPECT_EQ(alt_insert_fail.error(), REG_ESPACE);
  auto alt_merge_fail = pool.make_alt(alt_even, alt_odd);
  ASSERT_FALSE(alt_merge_fail.has_value());
  EXPECT_EQ(alt_merge_fail.error(), REG_ESPACE);

  // A new multi-bit ByteSet at MAX_NODE_LIMIT fails without incrementing
  // byte_set_count.
  ByteSet bs;
  bs.flip();
  auto bs_fail = pool.make_byte_set(bs);
  ASSERT_FALSE(bs_fail.has_value());
  EXPECT_EQ(bs_fail.error(), REG_ESPACE);
  EXPECT_EQ(pool.num_byte_sets(), size_t(0));
}

TEST(LlvmLibcRegexExprTest, BoundsGuardsAndNullableMask) {
  // Uninitialised pool safely resolves constant sentinels and rejects invalid
  // or out-of-range ExprIds.
  {
    ExprPool fresh;
    EXPECT_EQ(fresh.size(), size_t(0));
    EXPECT_TRUE(fresh.is_valid_input(EMPTY_SET_ID));
    EXPECT_TRUE(fresh.is_valid_input(EMPTY_STR_ID));
    EXPECT_FALSE(fresh.is_valid_input(INVALID_EXPR_ID));
    EXPECT_EQ(fresh.get(EMPTY_SET_ID).kind, ExprKind::EmptySet);
    EXPECT_EQ(fresh.get(EMPTY_STR_ID).kind, ExprKind::EmptyStr);
    auto expect_null = [&](ExprId id, uint8_t ctx, bool expected) {
      auto res = fresh.is_nullable(id, ctx);
      ASSERT_TRUE(res.has_value());
      EXPECT_EQ(*res, expected);
    };
    expect_null(EMPTY_SET_ID, ANCHOR_NONE, false);
    expect_null(EMPTY_STR_ID, ANCHOR_NONE, true);
    EXPECT_EQ(fresh.allocated_bytes(), size_t(0));
    auto expect_badpat = [](const auto &res) {
      ASSERT_FALSE(res.has_value());
      EXPECT_EQ(res.error(), REG_BADPAT);
    };
    expect_badpat(fresh.make_star(999));
    expect_badpat(fresh.make_repeat(999, 1, 2));
    expect_badpat(fresh.make_concat(999, EMPTY_STR_ID));
    expect_badpat(fresh.make_alt(EMPTY_SET_ID, 999));
    expect_badpat(fresh.make_anchor(ANCHOR_NONE));
  }

  ExprBuilder b;
  const ExprId bol = b.anchor(ANCHOR_BOL);
  const ExprId eol = b.anchor(ANCHOR_EOL);
  const ExprId both = b.anchor(ANCHOR_BOL | ANCHOR_EOL);
  const ExprId lit_a = b.lit('a');
  const ExprId bol_eol = b.cat(bol, eol);
  const ExprId bol_or_eol = b.alt(bol, eol);
  const ExprId bol_or_a = b.alt(bol, lit_a);
  const ExprId rep_bol = b.rep(bol, 2, 3);
  const ExprId rep_bol_0 = b.rep(bol, 0, 3);
  const ExprId star_bol = b.star(bol);
  const ExprId rep_bol_or_a = b.rep(bol_or_a, 2, 3);
  EXPECT_EQ(b.get(bol).nullable_mask, uint8_t(0b1010));
  EXPECT_EQ(b.get(eol).nullable_mask, uint8_t(0b1100));
  EXPECT_EQ(b.get(both).nullable_mask, uint8_t(0b1000));
  EXPECT_EQ(b.get(bol_eol).nullable_mask, uint8_t(0b1000));
  EXPECT_EQ(b.get(bol_or_eol).nullable_mask, uint8_t(0b1110));
  EXPECT_EQ(b.get(rep_bol).nullable_mask, uint8_t(0b1010));
  EXPECT_EQ(b.get(rep_bol_0).nullable_mask, uint8_t(0b1111));
  EXPECT_EQ(b.get(star_bol).nullable_mask, uint8_t(0b1111));
  EXPECT_EQ(b.get(rep_bol_or_a).nullable_mask, uint8_t(0b1010));

  // Extended word/buffer anchors set has_extended_anchors and evaluate
  // nullability iteratively against the full 8-bit anchor_ctx.
  const ExprId bow = b.anchor(ANCHOR_BOW);
  const ExprId eow = b.anchor(ANCHOR_EOW);
  const ExprId bow_or_eow = b.alt(bow, eow);
  const ExprId bow_and_bol = b.cat(bow, bol);
  EXPECT_TRUE(b.get(bow).has_extended_anchors);
  EXPECT_TRUE(b.get(bow_or_eow).has_extended_anchors);
  EXPECT_TRUE(b.get(bow_and_bol).has_extended_anchors);
  EXPECT_TRUE(b.is_nullable(bow_or_eow, ANCHOR_BOW));
  EXPECT_TRUE(b.is_nullable(bow_or_eow, ANCHOR_EOW));
  EXPECT_FALSE(b.is_nullable(bow_or_eow, ANCHOR_BOL));
  EXPECT_TRUE(b.is_nullable(bow_and_bol, ANCHOR_BOW | ANCHOR_BOL));
  EXPECT_FALSE(b.is_nullable(bow_and_bol, ANCHOR_BOW));
}

TEST(LlvmLibcRegexExprTest, DeepConcatFlatteningAndPrefixCoalesce) {
  ExprBuilder b;
  const ExprId lit_d = b.lit('d');

  // Flatten a 500-deep asymmetric left Concat spine (spilling
  // ReverseExprIdStack's 16-item inline block): P · d == a · (b · (c · ... d)).
  constexpr size_t DEPTH = 500;
  const ExprId prefix = b.cycle_literals("abc", DEPTH);
  const ExprId expected = b.cycle_literals("abc", DEPTH, lit_d);
  EXPECT_EQ(b.cat(prefix, lit_d), expected);

  // Coalesce 500-deep shared-prefix Concat spines in both argument orders:
  //   (P · d{1,2}) | (P · d{3,4}) -> P · d{1,4}
  //   (P · d{1,2}) | (P · d{4,5}) -> Alt (non-adjacent, unmerged)
  const ExprId p_1_2 = b.cycle_literals("abc", DEPTH, b.rep(lit_d, 1, 2));
  const ExprId p_3_4 = b.cycle_literals("abc", DEPTH, b.rep(lit_d, 3, 4));
  const ExprId p_4_5 = b.cycle_literals("abc", DEPTH, b.rep(lit_d, 4, 5));
  const ExprId p_1_4 = b.cycle_literals("abc", DEPTH, b.rep(lit_d, 1, 4));
  EXPECT_EQ(b.alt(p_1_2, p_3_4), p_1_4);
  EXPECT_EQ(b.alt(p_3_4, p_1_2), p_1_4);
  EXPECT_EQ(b.raw().get(b.alt(p_1_2, p_4_5)).kind, ExprKind::Alt);
}

TEST(LlvmLibcRegexExprTest, NestedRepeatStarUnwrapping) {
  ExprBuilder b;
  const ExprId lit_a = b.lit('a');

  // Unwrap nested repeats with min <= 1: ((a{1,2}){1,3})* -> a*
  const ExprId rep_1_2 = b.rep(lit_a, 1, 2);
  EXPECT_EQ(b.star(b.rep(rep_1_2, 1, 3)), b.star(lit_a));

  // Stop unwrapping once min >= 2: ((a{2,3}){0,2})* -> (a{2,3})*
  const ExprId rep_2_3 = b.rep(lit_a, 2, 3);
  EXPECT_EQ(b.star(b.rep(rep_2_3, 0, 2)), b.star(rep_2_3));
}

TEST(LlvmLibcRegexExprTest, WideAltSpineInsertAndBridging) {
  ExprBuilder b;
  constexpr size_t BRANCH_COUNT = 600;
  constexpr size_t ASC_COUNT = 64;
  // Pre-intern 600 distinct branches in ascending ExprId order.
  for (size_t i = 0; i < BRANCH_COUNT; ++i)
    ASSERT_NE(b.distinct_branch(i), INVALID_EXPR_ID) << "iteration " << i;

  const ExprId z_1_2 = b.rep('z', 1, 2);
  const ExprId z_3_4 = b.rep('z', 3, 4);
  const ExprId z_5_6 = b.rep('z', 5, 6);
  const ExprId z_1_6 = b.rep('z', 1, 6);

  // Ascending insertion onto a repeat-bearing spine exercises the formerly
  // cubic path (scanning past growing prefixes and spilling prefix in
  // insert_sorted_no_coalesce) and matches descending construction.
  ExprId asc_spine = z_1_2;
  ExprId desc_64 = z_1_2;
  for (size_t i = 0; i < ASC_COUNT; ++i) {
    asc_spine = b.alt(b.distinct_branch(i), asc_spine);
    desc_64 = b.alt(b.distinct_branch(ASC_COUNT - 1 - i), desc_64);
    ASSERT_NE(asc_spine, INVALID_EXPR_ID) << "iteration " << i;
  }
  EXPECT_EQ(asc_spine, desc_64);
  EXPECT_EQ(b.verify_alt_spine(asc_spine), ASC_COUNT + 1);

  // Build a 601-branch spine in descending order (O(BRANCH_COUNT) pool nodes)
  // so bridging and tail insertion spill ReverseExprIdStack across 38 blocks.
  ExprId spine = z_1_2;
  for (size_t i = BRANCH_COUNT; i > 0; --i) {
    spine = b.alt(b.distinct_branch(i - 1), spine);
    ASSERT_NE(spine, INVALID_EXPR_ID) << "iteration " << i;
  }

  // Bridging z{1,2} | z{5,6} | z{3,4} -> z{1,6} across 601 branches commutes,
  // stays strictly sorted, and replaces all three repeats.
  const ExprId with_5_6 = b.alt(spine, z_5_6);
  const ExprId bridged_lr = b.alt(with_5_6, z_3_4);
  const ExprId bridged_rl = b.alt(z_3_4, with_5_6);
  EXPECT_EQ(bridged_lr, bridged_rl);
  EXPECT_EQ(b.verify_alt_spine(bridged_lr), BRANCH_COUNT + 1);
  EXPECT_EQ(b.count_branch(bridged_lr, z_1_6), size_t(1));
  EXPECT_EQ(b.count_branch(bridged_lr, z_1_2), size_t(0));
  EXPECT_EQ(b.count_branch(bridged_lr, z_3_4), size_t(0));
  EXPECT_EQ(b.count_branch(bridged_lr, z_5_6), size_t(0));

  // Appending a fresh higher-ID branch spills all 601 prefix entries.
  const ExprId tail_appended = b.alt(bridged_lr, b.lit('~'));
  EXPECT_EQ(b.verify_alt_spine(tail_appended), BRANCH_COUNT + 2);
}

TEST(LlvmLibcRegexExprTest, TwoSpineAltMergeSpillAndCommutativity) {
  ExprBuilder b;

  // Merge two 48-branch Alt spines (spilling ReverseExprIdStack's 16-item
  // inline block) with shared branches, both plain and with bridged Repeat
  // intervals: (L | z{1,2} | z{5,6}) | (R | z{3,4}) -> L | R | z{1,6}.
  ExprId left_plain = EMPTY_SET_ID;
  ExprId right_plain = EMPTY_SET_ID;
  for (size_t i = 0; i < 24; ++i) {
    const ExprId shared = b.distinct_branch(60 + i);
    left_plain = b.alt(left_plain, b.distinct_branch(i * 2), shared);
    right_plain = b.alt(right_plain, b.distinct_branch(i * 2 + 1), shared);
    ASSERT_NE(left_plain, INVALID_EXPR_ID) << "iteration " << i;
    ASSERT_NE(right_plain, INVALID_EXPR_ID) << "iteration " << i;
  }
  const ExprId plain_lr = b.alt(left_plain, right_plain);
  EXPECT_EQ(plain_lr, b.alt(right_plain, left_plain));
  EXPECT_EQ(b.alt(left_plain, left_plain), left_plain);

  const ExprId left_rep = b.alt(left_plain, b.rep('z', 1, 2), b.rep('z', 5, 6));
  const ExprId right_rep = b.alt(right_plain, b.rep('z', 3, 4));
  const ExprId rep_want = b.alt(plain_lr, b.rep('z', 1, 6));
  EXPECT_EQ(b.alt(left_rep, right_rep), rep_want);
  EXPECT_EQ(b.alt(right_rep, left_rep), rep_want);

  // Cross-spine Repeat merges that break commutativity if one spine is
  // flattened asymmetrically into the other:
  //   (a | a*) | (ε | a{2,5})      -> a*
  //   (ε | a)  | (b{1,2} | a{1,2}) commutes in both orders
  const ExprId a_or_star = b.alt(b.lit('a'), b.star('a'));
  const ExprId eps_or_a25 = b.alt(EMPTY_STR_ID, b.rep('a', 2, 5));
  EXPECT_EQ(a_or_star, b.star('a'));
  EXPECT_EQ(b.alt(a_or_star, eps_or_a25), b.star('a'));
  EXPECT_EQ(b.alt(eps_or_a25, a_or_star), b.star('a'));

  const ExprId eps_or_a = b.alt(EMPTY_STR_ID, b.lit('a'));
  const ExprId b12_or_a12 = b.alt(b.rep('b', 1, 2), b.rep('a', 1, 2));
  EXPECT_EQ(b.alt(eps_or_a, b12_or_a12), b.alt(b12_or_a12, eps_or_a));

  // Disjoint two-spine merge where low_alt's ExprId precedes high_alt's head.
  const ExprId low_alt = b.alt(b.distinct_branch(100), b.distinct_branch(101));
  const ExprId high_alt = b.alt(b.distinct_branch(102), b.distinct_branch(103));
  ASSERT_LT(low_alt, b.get(high_alt).bin.left);
  const ExprId merged_disjoint = b.alt(low_alt, high_alt);
  EXPECT_EQ(merged_disjoint, b.alt(high_alt, low_alt));
  EXPECT_EQ(b.verify_alt_spine(merged_disjoint), size_t(4));
}

TEST(LlvmLibcRegexExprTest, AltCoalesceCascadesBetweenKeptAndTail) {
  ExprBuilder b;

  // Absorbing earlier ε widens a{1,3} -> a{0,3}, unlocking later b{1,2}·a{0,3}:
  //   a{2,3} | (ε | a | b{1,2}·a{0,3}) -> b{0,2}·a{0,3}.
  const ExprId concat_spine = b.alt(EMPTY_STR_ID, b.lit('a'),
                                    b.cat(b.rep('b', 1, 2), b.rep('a', 0, 3)));
  const ExprId concat_want = b.cat(b.rep('b', 0, 2), b.rep('a', 0, 3));
  EXPECT_EQ(b.alt(b.rep('a', 2, 3), concat_spine), concat_want);
  EXPECT_EQ(b.alt(concat_spine, b.rep('a', 2, 3)), concat_want);

  // Absorbing earlier ε turns a{1,∞} into a*, unlocking later b{1,2}·a*:
  //   a{2,2} | (ε | a | a{3,∞} | b{1,2}·a*) -> b{0,2}·a*.
  const ExprId star_spine =
      b.alt(EMPTY_STR_ID, b.lit('a'), b.rep('a', 3, REPEAT_INF),
            b.cat(b.rep('b', 1, 2), b.star('a')));
  EXPECT_EQ(b.alt(b.rep('a', 2, 2), star_spine),
            b.cat(b.rep('b', 0, 2), b.star('a')));

  // Absorbing earlier a from kept widens a{2,3} -> a{1,3}, unlocking later
  // nested (a{1,3}){2,3}:
  //   a{3,3} | (a | a{2,2} | (a{1,3}){2,3}) -> (a{1,3}){1,3}.
  const ExprId a_1_3 = b.rep('a', 1, 3);
  const ExprId nested_spine =
      b.alt(b.lit('a'), b.rep('a', 2, 2), b.rep(a_1_3, 2, 3));
  EXPECT_EQ(b.alt(b.rep('a', 3, 3), nested_spine), b.rep(a_1_3, 1, 3));

  // Preserving an unrelated middle branch m while bridging z{1,2} and z{5,6}:
  //   (z{1,2} | m | z{5,6}) | z{3,4} -> m | z{1,6}.
  const ExprId z_1_2 = b.rep('z', 1, 2);
  const ExprId m = b.lit('m');
  const ExprId z_5_6 = b.rep('z', 5, 6);
  ASSERT_LT(z_1_2, m);
  ASSERT_LT(m, z_5_6);
  EXPECT_EQ(b.alt(b.alt(z_1_2, m, z_5_6), b.rep('z', 3, 4)),
            b.alt(m, b.rep('z', 1, 6)));
}

TEST(LlvmLibcRegexExprTest, AltCoalescedBranchPlacement) {
  ExprBuilder b;
  // Intern in ascending ExprId order (a < b* < d < b{2,3} < f < b{1,3}) using
  // multi-byte branches for a/d/f/k/w so char-matcher merging stays orthogonal
  // to sorted spine placement.
  const ExprId a = b.distinct_branch(0);
  const ExprId star_b = b.star('b');
  const ExprId d = b.distinct_branch(1);
  const ExprId b_2_3 = b.rep('b', 2, 3);
  const ExprId f = b.distinct_branch(2);
  const ExprId b_1_3 = b.rep('b', 1, 3);
  ASSERT_LT(a, star_b);
  ASSERT_LT(star_b, d);
  ASSERT_LT(d, b_2_3);
  ASSERT_LT(b_2_3, f);
  ASSERT_LT(f, b_1_3);

  // Coalesced branch lands at the front: (d | b{2,3}) | b* -> b* | d.
  EXPECT_EQ(b.alt(b.alt(d, b_2_3), star_b), b.alt(star_b, d));

  // Coalesced branch lands between earlier skipped branches:
  //   (a | d | b{2,3}) | b*     -> a | b* | d
  //   (a | d | b{2,3} | f) | b* -> a | b* | d | f
  EXPECT_EQ(b.alt(b.alt(a, d, b_2_3), star_b), b.alt(a, star_b, d));
  EXPECT_EQ(b.alt(b.alt(a, d, b_2_3, f), star_b), b.alt(a, star_b, d, f));

  // Coalesced branch sorts past a later branch:
  //   (a | b{2,3} | f) | b -> a | f | b{1,3}.
  EXPECT_EQ(b.alt(b.alt(a, b_2_3, f), b.lit('b')), b.alt(a, f, b_1_3));

  // Coalesced branch lands right between skipped and remaining branches
  // (k < c{0,5} < c{0,2} < w < c{3,5}).
  const ExprId k = b.distinct_branch(3);
  const ExprId c_0_5 = b.rep('c', 0, 5);
  const ExprId c_0_2 = b.rep('c', 0, 2);
  const ExprId w = b.distinct_branch(4);
  const ExprId c_3_5 = b.rep('c', 3, 5);
  ASSERT_LT(k, c_0_5);
  ASSERT_LT(c_0_5, w);
  EXPECT_EQ(b.alt(c_3_5, b.alt(c_0_2, w)), b.alt(c_0_5, w));
  EXPECT_EQ(b.alt(c_3_5, b.alt(k, c_0_2, w)), b.alt(k, c_0_5, w));

  // Coalescing unwraps to a branch already later in the spine (q* and
  // (q{2,3})*): (R{0,3}){0,1} | ((R{0,3}){2,∞} | R*) -> R*.
  const ExprId q_0_3 = b.rep('q', 0, 3);
  const ExprId q03_2_inf = b.rep(q_0_3, 2, REPEAT_INF);
  const ExprId star_q = b.star('q');
  ASSERT_LT(q03_2_inf, star_q);
  EXPECT_EQ(b.alt(b.rep(q_0_3, 0, 1), b.alt(q03_2_inf, star_q)), star_q);

  const ExprId q_2_3 = b.rep('q', 2, 3);
  const ExprId r_0_3 = b.rep(q_2_3, 0, 3);
  const ExprId r03_2_inf = b.rep(r_0_3, 2, REPEAT_INF);
  const ExprId star_q23 = b.star(q_2_3);
  ASSERT_LT(r03_2_inf, star_q23);
  EXPECT_EQ(b.alt(b.rep(r_0_3, 0, 1), b.alt(r03_2_inf, star_q23)), star_q23);

  // Coalescing unwraps to a branch already earlier in the spine
  // (p* < (p{0,3}){2,∞}): (p{0,3}){0,1} | (p* | (p{0,3}){2,∞}) -> p*.
  const ExprId star_p = b.star('p');
  const ExprId p_0_3 = b.rep('p', 0, 3);
  const ExprId p03_2_inf = b.rep(p_0_3, 2, REPEAT_INF);
  ASSERT_LT(star_p, p03_2_inf);
  EXPECT_EQ(b.alt(b.rep(p_0_3, 0, 1), b.alt(star_p, p03_2_inf)), star_p);
}

TEST(LlvmLibcRegexExprTest, KleeneAndNullableSubsumption) {
  ExprBuilder b;
  const ExprId a = b.lit('a');
  const ExprId c = b.lit('c');
  const ExprId star_a = b.star(a);
  const ExprId opt_a = b.alt(EMPTY_STR_ID, a);
  const ExprId opt_c = b.alt(EMPTY_STR_ID, c);
  const ExprId a_1_2 = b.rep(a, 1, 2);

  // Star absorption and 3-way associativity:
  //   a | a* == a* | a == a*
  //   (a | a{1,2}) | a* == a | (a{1,2} | a*) == a*
  EXPECT_EQ(b.alt(a, star_a), star_a);
  EXPECT_EQ(b.alt(star_a, a), star_a);
  EXPECT_EQ(b.alt(b.alt(a, a_1_2), star_a), star_a);
  EXPECT_EQ(b.alt(a, b.alt(a_1_2, star_a)), star_a);
  EXPECT_EQ(b.alt(b.cat(a, c), b.cat(star_a, c)), b.cat(star_a, c));
  EXPECT_EQ(b.alt(b.cat(star_a, c), b.cat(a, c)), b.cat(star_a, c));
  EXPECT_EQ(b.alt(b.cat(c, a), b.cat(c, star_a)), b.cat(c, star_a));
  EXPECT_EQ(b.alt(b.cat(c, star_a), b.cat(c, a)), b.cat(c, star_a));

  // Redundant EmptyStr stripping for unconditionally-nullable branches, while
  // preserving anchored branches (EmptyStr | $ != $) and (ε | a) | (ε | c).
  EXPECT_EQ(b.alt(EMPTY_STR_ID, star_a), star_a);
  EXPECT_EQ(b.alt(star_a, EMPTY_STR_ID), star_a);
  EXPECT_EQ(b.alt(EMPTY_STR_ID, b.alt(c, star_a)), b.alt(c, star_a));
  EXPECT_EQ(b.alt(b.alt(EMPTY_STR_ID, c), star_a), b.alt(c, star_a));
  EXPECT_EQ(b.alt(EMPTY_STR_ID, b.cat(opt_a, opt_c)), b.cat(opt_a, opt_c));
  const ExprId eol = b.anchor(ANCHOR_EOL);
  const ExprId opt_eol = b.alt(EMPTY_STR_ID, eol);
  EXPECT_NE(opt_eol, eol);
  EXPECT_TRUE(b.is_nullable(opt_eol, ANCHOR_NONE));
  EXPECT_FALSE(b.is_nullable(eol, ANCHOR_NONE));
  const ExprId opt_a_or_c = b.alt(opt_a, opt_c);
  EXPECT_TRUE(b.is_nullable(opt_a_or_c, ANCHOR_NONE));
  EXPECT_EQ(opt_a_or_c, b.alt(EMPTY_STR_ID, b.case_lit('a', 'c')));
  EXPECT_EQ(b.verify_alt_spine(opt_a_or_c), size_t(2));

  // Kleene star idempotence closure in make_star and make_concat:
  //   (a?)* == a*, (a · a*)* == a*, (a* · a)* == a*, (a+)* == a*,
  //   a* · a* == a*, a* · (a* · c) == a* · c.
  EXPECT_EQ(b.star(opt_a), star_a);
  EXPECT_EQ(b.star(b.cat(a, star_a)), star_a);
  EXPECT_EQ(b.star(b.cat(star_a, a)), star_a);
  EXPECT_EQ(b.star(b.rep(a, 1, REPEAT_INF)), star_a);
  EXPECT_EQ(b.cat(star_a, star_a), star_a);
  EXPECT_EQ(b.cat(star_a, b.cat(star_a, c)), b.cat(star_a, c));
  EXPECT_EQ(b.cat(b.cat(star_a, star_a), c), b.cat(star_a, c));

  // AltSub nullable-prefix and nullable-suffix subsumption, preserving
  // anchored prefixes (^ · c | c != ^ · c).
  const ExprId opt_a_c = b.cat(opt_a, c);
  EXPECT_EQ(b.alt(c, opt_a_c), opt_a_c);
  EXPECT_EQ(b.alt(opt_a_c, c), opt_a_c);
  const ExprId c_opt_a = b.cat(c, opt_a);
  EXPECT_EQ(b.alt(c, c_opt_a), c_opt_a);
  EXPECT_EQ(b.alt(c_opt_a, c), c_opt_a);
  const ExprId two_opt_c = b.cat(opt_a, b.cat(opt_c, b.lit('d')));
  EXPECT_EQ(b.alt(b.lit('d'), two_opt_c), two_opt_c);
  const ExprId bol_c = b.cat(b.anchor(ANCHOR_BOL), c);
  EXPECT_NE(b.alt(c, bol_c), bol_c);

  // (a?)^20 · b: AltSub collapses alternating tails E_{k-1} | E_{k-2} ->
  // E_{k-1} in O(N) total pool nodes instead of O(N^2) (previously 444 nodes).
  ExprBuilder chain;
  const ExprId ca = chain.lit('a');
  const ExprId cb = chain.lit('b');
  const ExprId chain_opt_a = chain.alt(EMPTY_STR_ID, ca);
  ExprId tails[21];
  tails[0] = cb;
  for (size_t i = 1; i <= 20; ++i)
    tails[i] = chain.cat(chain_opt_a, tails[i - 1]);
  const size_t compiled_nodes = chain.raw().size();
  EXPECT_LE(compiled_nodes, size_t(32));
  for (size_t i = 20; i >= 1; --i)
    EXPECT_EQ(chain.alt(tails[i - 1], tails[i]), tails[i]);
  EXPECT_EQ(chain.raw().size(), compiled_nodes);
}

TEST(LlvmLibcRegexExprTest, GenerationalFreezeFlushAndReset) {
  ExprBuilder b;
  const ExprId a = b.lit('a');
  const ExprId b_lit = b.lit('b');
  ByteSet bs0;
  bs0.set('0');
  bs0.set('1');
  bs0.set('2');
  const ExprId base_bs = b.byte_set(bs0);
  const ExprId base_root = b.cat(a, b.cat(base_bs, b_lit));

  ExprPool &pool = b.raw();
  ASSERT_TRUE(pool.freeze_compile_generation());
  EXPECT_TRUE(pool.is_frozen());
  const ExprId base_count = pool.base_size();
  EXPECT_EQ(pool.size(), size_t(base_count));
  EXPECT_TRUE(pool.get_base(base_root) == pool.get(base_root));
  EXPECT_TRUE(pool.get_base_byte_set(pool.get_base(base_bs).byte_set_id) ==
              bs0);

  // Allocate dead Gen-1 nodes and a Gen-1 ByteSet, plus one live Gen-1 root.
  ByteSet bs1;
  bs1.set('x');
  bs1.set('y');
  bs1.set('z');
  const ExprId g1_dead_bs = b.byte_set(bs1);
  EXPECT_GT(g1_dead_bs, base_count);
  for (uint8_t c = 'c'; c <= 'w'; ++c)
    (void)b.cat(b.lit(c), base_root);

  ByteSet bs2;
  bs2.set('p');
  bs2.set('q');
  bs2.set('r');
  const ExprId live_bs = b.byte_set(bs2);
  const ExprId live_alt = b.alt(b.cat(live_bs, b_lit), b.cat(a, live_bs));
  const size_t before_flush = pool.size();
  EXPECT_GT(before_flush, size_t(base_count) + 20);
  EXPECT_EQ(pool.num_byte_sets(), size_t(3));

  ExprId roots[1] = {live_alt};
  pool.flush_runtime_generation(roots);
  const ExprId compacted = roots[0];
  EXPECT_LT(pool.size(), before_flush);
  EXPECT_GT(pool.size(), size_t(base_count));
  // Dead Gen-1 ByteSet bs1 was reclaimed while bs0 and bs2 survive.
  EXPECT_EQ(pool.num_byte_sets(), size_t(2));
  // Surviving Alt spine stays canonical and hash-consed after compaction.
  EXPECT_EQ(b.verify_alt_spine(compacted), size_t(2));
  const ExprId re_live_bs = b.byte_set(bs2);
  const ExprId re_live_alt =
      b.alt(b.cat(re_live_bs, b_lit), b.cat(a, re_live_bs));
  EXPECT_EQ(re_live_alt, compacted);

  // Reset discards all Gen-1 nodes and ByteSets, leaving Gen-0 intact.
  pool.reset_to_base_generation();
  EXPECT_EQ(pool.size(), size_t(base_count));
  EXPECT_EQ(pool.num_byte_sets(), size_t(1));
  EXPECT_TRUE(pool.get_base(base_root) == pool.get(base_root));
  EXPECT_EQ(b.cat(a, b.cat(base_bs, b_lit)), base_root);
}

TEST(LlvmLibcRegexExprTest, ByteSetLimit) {
  using LIBC_NAMESPACE::ErrorOr;
  ExprPool pool;
  // Build distinct 3-bit ByteSets so they do not fold into 1/2-byte Literals:
  // bit 0 is always set, plus two distinct bits from (idx / 64, idx % 64).
  auto triple_set = [](size_t idx) -> ByteSet {
    ByteSet bs;
    bs.set(0);
    bs.set(1 + (idx / 64));
    bs.set(128 + (idx % 64));
    return bs;
  };

  ExprId first_id = INVALID_EXPR_ID;
  ExprId last_id = INVALID_EXPR_ID;
  for (size_t i = 0; i < ExprPool::MAX_BYTE_SETS; ++i) {
    ErrorOr<ExprId> res = pool.make_byte_set(triple_set(i));
    ASSERT_TRUE(res.has_value());
    if (i == 0)
      first_id = *res;
    if (i == ExprPool::MAX_BYTE_SETS - 1)
      last_id = *res;
  }
  EXPECT_EQ(pool.num_byte_sets(), ExprPool::MAX_BYTE_SETS);

  // Deduplication hits against existing ByteSets still succeed at the cap.
  ErrorOr<ExprId> hit_first = pool.make_byte_set(triple_set(0));
  ASSERT_TRUE(hit_first.has_value());
  EXPECT_EQ(*hit_first, first_id);
  ErrorOr<ExprId> hit_last =
      pool.make_byte_set(triple_set(ExprPool::MAX_BYTE_SETS - 1));
  ASSERT_TRUE(hit_last.has_value());
  EXPECT_EQ(*hit_last, last_id);
  EXPECT_EQ(pool.num_byte_sets(), ExprPool::MAX_BYTE_SETS);

  // 0-bit, 1-bit, and 2-bit sets fold before the ByteSet table and still work.
  ByteSet empty_bs;
  ErrorOr<ExprId> empty_res = pool.make_byte_set(empty_bs);
  ASSERT_TRUE(empty_res.has_value());
  EXPECT_EQ(*empty_res, EMPTY_SET_ID);
  ByteSet one_bs;
  one_bs.set('x');
  ErrorOr<ExprId> one_res = pool.make_byte_set(one_bs);
  ASSERT_TRUE(one_res.has_value());
  EXPECT_EQ(pool.get(*one_res).kind, ExprKind::Literal);

  // One additional distinct multi-bit ByteSet exceeds MAX_BYTE_SETS.
  ErrorOr<ExprId> over =
      pool.make_byte_set(triple_set(ExprPool::MAX_BYTE_SETS));
  ASSERT_FALSE(over.has_value());
  EXPECT_EQ(over.error(), REG_ESPACE);
  EXPECT_EQ(pool.num_byte_sets(), ExprPool::MAX_BYTE_SETS);
}
