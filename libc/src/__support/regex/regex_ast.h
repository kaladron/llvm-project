//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// AST nodes for Regular Expressions (Class Definitions).
///
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIBC_SRC___SUPPORT_REGEX_REGEX_AST_H
#define LLVM_LIBC_SRC___SUPPORT_REGEX_REGEX_AST_H

#include "hdr/limits_macros.h"
#include "hdr/regex_macros.h"
#include "hdr/stdint_proxy.h"
#include "hdr/types/size_t.h"
#include "src/__support/CPP/bitset.h"
#include "src/__support/CPP/string_view.h"
#include "src/__support/ctype_utils.h"
#include "src/__support/libc_assert.h"
#include "src/__support/macros/attributes.h"
#include "src/__support/macros/config.h"

namespace LIBC_NAMESPACE_DECL {
namespace regex {

/// 32-bit index identifying a unique node in an ExprPool.
using ExprId = uint32_t;
inline constexpr ExprId INVALID_EXPR_ID = 0;
inline constexpr ExprId EMPTY_SET_ID = 1;
inline constexpr ExprId EMPTY_STR_ID = 2;

/// Sentinel upper bound representing unbounded repetition in Repeat(body, m,
/// REPEAT_INF); never collides with parsed bounds (<= RE_DUP_MAX = 255).
inline constexpr uint16_t REPEAT_INF = 0xFFFF;

/// Compile-time guard against nested repetition bombs (e.g. (a{255}){255});
/// ExprPool::MAX_NODE_LIMIT bounds lazy runtime state growth.
inline constexpr uint16_t MAX_REPEAT_EXPANSION = 32768;
static_assert(MAX_REPEAT_EXPANSION < REPEAT_INF,
              "MAX_REPEAT_EXPANSION must leave headroom below REPEAT_INF");
static_assert(RE_DUP_MAX < REPEAT_INF,
              "RE_DUP_MAX must not collide with REPEAT_INF");

/// One bit per possible byte value (2^CHAR_BIT = 256), allowing O(1)
/// membership tests for wildcards and bracket expressions.
inline constexpr size_t BYTE_SET_BITS = size_t(1) << CHAR_BIT;
using ByteSet = cpp::bitset<BYTE_SET_BITS>;

/// Bitmask flags identifying zero-width boundary assertions.
enum AnchorKind : uint8_t {
  ANCHOR_NONE = 0,
  ANCHOR_BOL = 1 << 0,
  ANCHOR_EOL = 1 << 1,
  ANCHOR_BOW = 1 << 2,
  ANCHOR_EOW = 1 << 3,
  ANCHOR_WB = 1 << 4,
  ANCHOR_NWB = 1 << 5,
  ANCHOR_BUF_BOL = 1 << 6,
  ANCHOR_BUF_EOL = 1 << 7,
};

/// Mask of the two basic line anchors tracked directly by Expr::nullable_mask.
inline constexpr uint8_t BASIC_ANCHORS_MASK = ANCHOR_BOL | ANCHOR_EOL;
static_assert(BASIC_ANCHORS_MASK == 0x3,
              "4-bit nullable_mask covers exactly 2 basic anchor bits");
/// Mask of all supported AnchorKind flags.
inline constexpr uint8_t ALL_ANCHORS_MASK =
    ANCHOR_BOL | ANCHOR_EOL | ANCHOR_BOW | ANCHOR_EOW | ANCHOR_WB | ANCHOR_NWB |
    ANCHOR_BUF_BOL | ANCHOR_BUF_EOL;
/// 4-bit nullability truth table masks across basic anchor_ctx values 0..3.
inline constexpr uint8_t NULLABLE_NEVER = 0x0;
inline constexpr uint8_t NULLABLE_NO_ANCHORS = 1u << ANCHOR_NONE;
inline constexpr uint8_t NULLABLE_ALWAYS = 0xF;

/// Enumeration of Regular Expression AST node types.
enum class ExprKind : uint8_t {
  /// Represents the empty set (matches nothing).
  EmptySet,
  /// Represents the empty string (matches the empty string).
  EmptyStr,
  /// A literal character match.
  Literal,
  /// A zero-width boundary assertion (^ or $).
  Anchor,
  /// A 256-bit character class or wildcard match.
  ByteSet,
  /// Concatenation of two expressions (left followed by right).
  Concat,
  /// Alternation between two expressions (left or right).
  Alt,
  /// Zero or more repetitions of a sub-expression (body*).
  Star,
  /// Bounded or lower-bounded repetitions of a sub-expression (body{min,max}).
  Repeat,
};

/// Returns true iff kind matches a single byte (Literal or ByteSet).
constexpr bool is_char_matcher(ExprKind kind) {
  return kind == ExprKind::Literal || kind == ExprKind::ByteSet;
}

/// A node in the Regular Expression Abstract Syntax Tree.
///
/// Expressions are represented as a hash-consed DAG to enable efficient
/// derivative-based matching. This structure is intended to be managed by
/// an ExprPool.
struct Expr {
  struct Binary {
    ExprId left;
    ExprId right;
  };
  struct RepeatBounds {
    ExprId body;
    uint16_t min;
    uint16_t max;
  };
  /// One or two literal byte values matched by ExprKind::Literal (lo <= hi).
  /// Single-byte literals store lo == hi; case-folded ASCII letters store both
  /// cases without allocating a 32-byte ByteSet.
  struct LiteralBytes {
    uint8_t lo;
    uint8_t hi;
  };
  static_assert(sizeof(Binary) == sizeof(uint64_t));
  static_assert(sizeof(RepeatBounds) == sizeof(uint64_t));
  static_assert(sizeof(LiteralBytes) == sizeof(uint16_t));

  /// The type of this expression node.
  ExprKind kind = ExprKind::EmptySet;
  /// 4-bit truth table of empty-string nullability across basic anchor_ctx 0..3
  /// (bit c is 1 iff this node matches empty when active basic anchors == c).
  /// When has_extended_anchors is true, nullable_mask is NULLABLE_NEVER and
  /// nullability is evaluated iteratively against the full 8-bit anchor_ctx.
  uint8_t nullable_mask : 4 = NULLABLE_NEVER;
  /// Whether this expression or any child may participate in alternation
  /// coalescing or subsumption (EmptyStr, Star, or Repeat).
  bool can_coalesce : 1 = false;
  /// True iff empty-string nullability depends on extended word/buffer anchors.
  bool has_extended_anchors : 1 = false;
  /// Saturated cumulative repetition multiplier for O(1) DAG expansion checks.
  uint16_t rep_expansion = 1;
  /// Precomputed 32-bit structural hash for O(1) lookup and rehashing.
  uint32_t hash = 0;
  union {
    /// Sub-expressions for Concat and Alt nodes.
    Binary bin = {INVALID_EXPR_ID, INVALID_EXPR_ID};
    /// Sub-expression and bounds for Repeat nodes.
    RepeatBounds rep;
    /// Sub-expression for Star nodes.
    ExprId body;
    /// Index into ExprPool::byte_sets for ByteSet nodes.
    uint32_t byte_set_id;
    /// Bitmask of AnchorKind flags for Anchor nodes.
    uint8_t anchor_mask;
    /// One or two matched byte values for Literal nodes (lo <= hi).
    LiteralBytes lit;
  };

  /// Default constructor creates an EmptySet node.
  /// Public to allow array allocation in ExprPool::Block.
  constexpr Expr() = default;

private:
  /// Computes the 4-bit nullability truth table for an Anchor bitmask.
  static constexpr uint8_t anchor_nullable_mask(uint8_t mask) {
    uint8_t out = 0;
    for (uint8_t ctx = 0; ctx < 4; ++ctx)
      if ((ctx & mask) == mask)
        out |= static_cast<uint8_t>(1u << ctx);
    return out;
  }

  /// Create a leaf node with a specific nullability mask (and optional bytes).
  constexpr Expr(ExprKind k, uint8_t null_mask, bool coalesce, uint8_t lo = 0,
                 uint8_t hi = 0)
      : kind(k), nullable_mask(null_mask & NULLABLE_ALWAYS),
        can_coalesce(coalesce), lit{lo, hi} {}
  /// Create an Anchor node.
  constexpr Expr(uint8_t mask)
      : kind(ExprKind::Anchor),
        nullable_mask(((mask & ~BASIC_ANCHORS_MASK) != 0)
                          ? NULLABLE_NEVER
                          : (anchor_nullable_mask(mask) & NULLABLE_ALWAYS)),
        has_extended_anchors((mask & ~BASIC_ANCHORS_MASK) != 0),
        anchor_mask(mask) {}
  /// Create a ByteSet node.
  constexpr Expr(uint32_t bs_id)
      : kind(ExprKind::ByteSet), byte_set_id(bs_id) {}
  /// Create a Star node.
  constexpr Expr(ExprId b, uint16_t exp)
      : kind(ExprKind::Star), nullable_mask(NULLABLE_ALWAYS),
        can_coalesce(true), rep_expansion(exp), body(b) {}
  /// Create a Repeat node.
  constexpr Expr(ExprId b, uint16_t min_rep, uint16_t max_rep,
                 uint8_t body_null_mask, bool body_ext_anchors, uint16_t exp)
      : kind(ExprKind::Repeat),
        nullable_mask(((min_rep == 0) ? NULLABLE_ALWAYS : body_null_mask) &
                      NULLABLE_ALWAYS),
        can_coalesce(true),
        has_extended_anchors(min_rep > 0 && body_ext_anchors),
        rep_expansion(exp), rep{b, min_rep, max_rep} {}
  /// Create a binary node (Concat or Alt).
  constexpr Expr(ExprKind k, uint8_t null_mask, bool coalesce, bool ext_anchors,
                 uint16_t exp, ExprId l, ExprId r)
      : kind(k), nullable_mask(null_mask & NULLABLE_ALWAYS),
        can_coalesce(coalesce), has_extended_anchors(ext_anchors),
        rep_expansion(exp), bin{l, r} {}

public:
  static constexpr Expr make_empty_set() {
    return Expr(ExprKind::EmptySet, NULLABLE_NEVER, false);
  }
  static constexpr Expr make_empty_str() {
    return Expr(ExprKind::EmptyStr, NULLABLE_ALWAYS, true);
  }
  static constexpr Expr make_literal(uint8_t c) {
    return Expr(ExprKind::Literal, NULLABLE_NEVER, false, c, c);
  }
  static constexpr Expr make_case_literal(uint8_t c1, uint8_t c2) {
    return Expr(ExprKind::Literal, NULLABLE_NEVER, false, c1 < c2 ? c1 : c2,
                c1 < c2 ? c2 : c1);
  }
  static constexpr Expr make_anchor(uint8_t mask) { return Expr(mask); }
  static constexpr Expr make_byte_set(uint32_t bs_id) { return Expr(bs_id); }
  static constexpr Expr make_star(ExprId b, uint16_t exp) {
    return Expr(b, exp);
  }
  static constexpr Expr make_repeat(ExprId b, uint16_t min_rep,
                                    uint16_t max_rep, uint8_t body_null_mask,
                                    bool body_ext_anchors, uint16_t exp) {
    return Expr(b, min_rep, max_rep, body_null_mask, body_ext_anchors, exp);
  }
  static constexpr Expr make_concat(ExprId l, ExprId r, uint8_t null_mask,
                                    bool coalesce, bool ext_anchors,
                                    uint16_t exp) {
    return Expr(ExprKind::Concat, null_mask, coalesce, ext_anchors, exp, l, r);
  }
  static constexpr Expr make_alt(ExprId l, ExprId r, uint8_t null_mask,
                                 bool coalesce, bool ext_anchors,
                                 uint16_t exp) {
    return Expr(ExprKind::Alt, null_mask, coalesce, ext_anchors, exp, l, r);
  }

  /// Equivalence check for hash-consing.
  constexpr bool operator==(const Expr &other) const {
    if (kind != other.kind)
      return false;
    switch (kind) {
    case ExprKind::EmptySet:
    case ExprKind::EmptyStr:
      return true;
    case ExprKind::Literal:
      return lit.lo == other.lit.lo && lit.hi == other.lit.hi;
    case ExprKind::Anchor:
      return anchor_mask == other.anchor_mask;
    case ExprKind::ByteSet:
      return byte_set_id == other.byte_set_id;
    case ExprKind::Star:
      return body == other.body;
    case ExprKind::Repeat:
      return rep.body == other.rep.body && rep.min == other.rep.min &&
             rep.max == other.rep.max;
    case ExprKind::Concat:
    case ExprKind::Alt:
      return bin.left == other.bin.left && bin.right == other.bin.right;
    }
    __builtin_unreachable();
  }
};
static_assert(sizeof(Expr) == 16, "Expr must remain 16 bytes");

/// Outcome of evaluating a regular expression against an input string.
enum class MatchResult {
  Match,
  NoMatch,
  OutOfMemory,
};

/// Byte offset range [start, end) of a whole match within input.
struct MatchSpan {
  size_t start = 0;
  size_t end = 0;
};

/// Returns true iff byte c is a POSIX C-locale word character ([A-Za-z0-9_]).
LIBC_INLINE constexpr bool is_word_byte(uint8_t c) {
  return internal::isalnum(static_cast<char>(c)) || c == '_';
}

/// Computes the active AnchorKind bitmask at boundary position pos in input.
LIBC_INLINE constexpr uint8_t anchor_ctx_at(cpp::string_view input, size_t pos,
                                            int cflags, int eflags) {
  LIBC_ASSERT(pos <= input.size());
  uint8_t ctx = ANCHOR_NONE;
  const bool at_buf_start = pos == 0 && !(eflags & REG_NOTBOL);
  const bool at_buf_end = pos == input.size() && !(eflags & REG_NOTEOL);
  // Buffer anchors (\`, \A, \', \z) depend solely on buffer boundaries,
  // matching glibc where REG_NOTBOL/REG_NOTEOL suppress only ^ and $.
  if (pos == 0)
    ctx |= ANCHOR_BUF_BOL;
  if (at_buf_start)
    ctx |= ANCHOR_BOL;
  else if (pos > 0 && (cflags & REG_NEWLINE) && input[pos - 1] == '\n')
    ctx |= ANCHOR_BOL;
  if (pos == input.size())
    ctx |= ANCHOR_BUF_EOL;
  if (at_buf_end)
    ctx |= ANCHOR_EOL;
  else if (pos < input.size() && (cflags & REG_NEWLINE) && input[pos] == '\n')
    ctx |= ANCHOR_EOL;
  const bool w_prev =
      pos > 0 && is_word_byte(static_cast<uint8_t>(input[pos - 1]));
  const bool w_curr =
      pos < input.size() && is_word_byte(static_cast<uint8_t>(input[pos]));
  if (!w_prev && w_curr)
    ctx |= ANCHOR_BOW;
  if (w_prev && !w_curr)
    ctx |= ANCHOR_EOW;
  if (w_prev != w_curr)
    ctx |= ANCHOR_WB;
  else
    ctx |= ANCHOR_NWB;
  return ctx;
}

} // namespace regex
} // namespace LIBC_NAMESPACE_DECL

#endif // LLVM_LIBC_SRC___SUPPORT_REGEX_REGEX_AST_H
