//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// UTF-8 decoding and byte-level range trie compilation implementation.
///
//===----------------------------------------------------------------------===//

#include "src/__support/regex/regex_utf8.h"

#include "hdr/regex_macros.h"
#include "hdr/stdint_proxy.h"
#include "hdr/types/char32_t.h"
#include "hdr/types/char8_t.h"
#include "hdr/types/size_t.h"
#include "src/__support/CPP/algorithm.h"
#include "src/__support/CPP/array.h"
#include "src/__support/CPP/string_view.h"
#include "src/__support/error_or.h"
#include "src/__support/libc_assert.h"
#include "src/__support/macros/config.h"
#include "src/__support/regex/regex_ast.h"
#include "src/__support/regex/regex_expr_pool.h"
#include "src/__support/regex/regex_submatch.h"
#include "src/__support/wchar/character_converter.h"
#include "src/__support/wchar/mbstate.h"

namespace LIBC_NAMESPACE_DECL {
namespace regex {

namespace {

constexpr char32_t UTF8_MAX_CP = 0x10FFFF;
constexpr char32_t SURROGATE_LO = 0xD800;
constexpr char32_t SURROGATE_HI = 0xDFFF;

static bool is_canonical_utf8(char32_t cp, size_t len) {
  switch (len) {
  case 1:
    return cp <= 0x7F;
  case 2:
    return cp >= 0x80 && cp <= 0x7FF;
  case 3:
    return cp >= 0x800 && cp <= 0xFFFF &&
           (cp < SURROGATE_LO || cp > SURROGATE_HI);
  case 4:
    return cp >= 0x10000 && cp <= UTF8_MAX_CP;
  default:
    return false;
  }
}

static size_t encode_utf8(char32_t cp, cpp::array<uint8_t, 4> &out) {
  internal::mbstate st{};
  internal::CharacterConverter conv(&st);
  const int rc = conv.push(cp);
  LIBC_ASSERT(rc == 0);
  (void)rc;
  size_t len = 0;
  while (!conv.isEmpty() && len < 4) {
    ErrorOr<char8_t> b = conv.pop_utf8();
    LIBC_ASSERT(b.has_value());
    out[len] = static_cast<uint8_t>(*b);
    ++len;
  }
  return len;
}

static ErrorOr<ExprId> make_byte_range(uint8_t lo, uint8_t hi, ExprPool &pool,
                                       SubmatchTree *submatch,
                                       SubmatchId *out_sub) {
  ErrorOr<ExprId> eid = INVALID_EXPR_ID;
  if (lo == hi) {
    eid = pool.make_lit(lo);
  } else {
    ByteSet bs;
    bs.set_range(lo, hi);
    eid = pool.make_byte_set(bs);
  }
  if (!eid.has_value())
    return eid;
  if (submatch != nullptr && out_sub != nullptr) {
    ErrorOr<SubmatchId> sid = submatch->make_leaf_from_expr(*eid, pool);
    if (!sid.has_value())
      return Error(sid.error());
    *out_sub = *sid;
  }
  return eid;
}

struct ByteSeqRange {
  cpp::array<uint8_t, 4> lo{};
  cpp::array<uint8_t, 4> hi{};
  uint8_t len = 0;
};

struct RangeAccumulator {
  ExprId expr = EMPTY_SET_ID;
  SubmatchId sub = INVALID_SUBMATCH_ID;

  ErrorOr<bool> add_branch(ExprId e, SubmatchId s, ExprPool &pool,
                           SubmatchTree *submatch) {
    if (expr == EMPTY_SET_ID) {
      expr = e;
      sub = s;
      return true;
    }
    ErrorOr<ExprId> merged = pool.make_alt(expr, e);
    if (!merged.has_value())
      return Error(merged.error());
    expr = *merged;
    if (submatch != nullptr) {
      ErrorOr<SubmatchId> smerged = submatch->make_alt(sub, s);
      if (!smerged.has_value())
        return Error(smerged.error());
      sub = *smerged;
    }
    return true;
  }
};

// Emits a single flat Concat of byte ranges [r.lo[i]..r.hi[i]] for i=0..len-1.
static ErrorOr<bool> emit_flat_seq(const ByteSeqRange &r, ExprPool &pool,
                                   SubmatchTree *submatch,
                                   RangeAccumulator &acc) {
  ExprId seq_expr = EMPTY_STR_ID;
  SubmatchId seq_sub = INVALID_SUBMATCH_ID;
  cpp::array<SubmatchId, 4> sub_parts{};
  // Fold ExprPool right-to-left (right-associated) and SubmatchTree
  // left-to-right (POSIX left-associative).
  for (size_t i = r.len; i > 0; --i) {
    const size_t idx = i - 1;
    SubmatchId part_sub = INVALID_SUBMATCH_ID;
    ErrorOr<ExprId> part = make_byte_range(
        r.lo[idx], r.hi[idx], pool, submatch, submatch ? &part_sub : nullptr);
    if (!part.has_value())
      return Error(part.error());
    sub_parts[idx] = part_sub;
    ErrorOr<ExprId> cat = pool.make_concat(*part, seq_expr);
    if (!cat.has_value())
      return Error(cat.error());
    seq_expr = *cat;
  }
  if (submatch != nullptr) {
    seq_sub = sub_parts[0];
    for (size_t i = 1; i < r.len; ++i) {
      ErrorOr<SubmatchId> cat = submatch->make_concat(seq_sub, sub_parts[i]);
      if (!cat.has_value())
        return Error(cat.error());
      seq_sub = *cat;
    }
  }
  return acc.add_branch(seq_expr, seq_sub, pool, submatch);
}

// Iteratively splits a uniform-byte-length UTF-8 range [lo, hi] into disjoint
// Cartesian byte-range sequences (at most 6 splits for 4-byte UTF-8).
static ErrorOr<bool> emit_uniform_len_range(char32_t lo_cp, char32_t hi_cp,
                                            ExprPool &pool,
                                            SubmatchTree *submatch,
                                            RangeAccumulator &acc) {
  ByteSeqRange init{};
  init.len = static_cast<uint8_t>(encode_utf8(lo_cp, init.lo));
  const size_t hi_len = encode_utf8(hi_cp, init.hi);
  LIBC_ASSERT(init.len == hi_len && init.len >= 2 && init.len <= 4);
  (void)hi_len;

  // Bounded work stack: a 4-byte range pushes at most 2 pending siblings per
  // byte level (depth <= 4 -> max stack depth 8).
  cpp::array<ByteSeqRange, 10> stack{};
  size_t sp = 0;
  stack[sp] = init;
  ++sp;

  while (sp > 0) {
    --sp;
    const ByteSeqRange cur = stack[sp];
    size_t diff = 0;
    while (diff < cur.len && cur.lo[diff] == cur.hi[diff])
      ++diff;

    bool tail_full_lo = true;
    bool tail_full_hi = true;
    for (size_t j = diff + 1; j < cur.len; ++j) {
      if (cur.lo[j] != 0x80)
        tail_full_lo = false;
      if (cur.hi[j] != 0xBF)
        tail_full_hi = false;
    }
    if (diff == cur.len || (tail_full_lo && tail_full_hi)) {
      ErrorOr<bool> ok = emit_flat_seq(cur, pool, submatch, acc);
      if (!ok.has_value())
        return ok;
      continue;
    }

    // Push in reverse order (upper, middle, lower) so LIFO emits ascending.
    uint8_t mid_lo = cur.lo[diff];
    uint8_t mid_hi = cur.hi[diff];

    if (!tail_full_hi) {
      ByteSeqRange upper = cur;
      for (size_t j = 0; j <= diff; ++j)
        upper.lo[j] = cur.hi[j];
      for (size_t j = diff + 1; j < cur.len; ++j)
        upper.lo[j] = 0x80;
      LIBC_ASSERT(sp < stack.size());
      stack[sp] = upper;
      ++sp;
      --mid_hi;
    }

    if (!tail_full_lo)
      ++mid_lo;

    if (mid_lo <= mid_hi) {
      ByteSeqRange mid = cur;
      mid.lo[diff] = mid_lo;
      mid.hi[diff] = mid_hi;
      for (size_t j = diff + 1; j < cur.len; ++j) {
        mid.lo[j] = 0x80;
        mid.hi[j] = 0xBF;
      }
      LIBC_ASSERT(sp < stack.size());
      stack[sp] = mid;
      ++sp;
    }

    if (!tail_full_lo) {
      ByteSeqRange lower = cur;
      for (size_t j = 0; j <= diff; ++j)
        lower.hi[j] = cur.lo[j];
      for (size_t j = diff + 1; j < cur.len; ++j)
        lower.hi[j] = 0xBF;
      LIBC_ASSERT(sp < stack.size());
      stack[sp] = lower;
      ++sp;
    }
  }
  return true;
}

} // namespace

bool decode_utf8_prefix(cpp::string_view s, char32_t &out_cp, size_t &out_len) {
  if (s.empty())
    return false;
  const uint8_t first = static_cast<uint8_t>(s[0]);
  if (first < 0x80) {
    out_cp = static_cast<char32_t>(first);
    out_len = 1;
    return true;
  }

  internal::mbstate st{};
  internal::CharacterConverter conv(&st);
  size_t consumed = 0;
  while (consumed < s.size() && consumed < 4 && !conv.isFull()) {
    if (conv.push(static_cast<char8_t>(s[consumed])) != 0)
      return false;
    ++consumed;
  }
  if (!conv.isFull())
    return false;
  ErrorOr<char32_t> cp = conv.pop_utf32();
  if (!cp.has_value() || !is_canonical_utf8(*cp, consumed))
    return false;
  out_cp = *cp;
  out_len = consumed;
  return true;
}

ErrorOr<ExprId> compile_utf8_codepoint(char32_t cp, ExprPool &pool,
                                       SubmatchTree *submatch,
                                       SubmatchId *out_sub) {
  if (cp < 0x80)
    return make_byte_range(static_cast<uint8_t>(cp), static_cast<uint8_t>(cp),
                           pool, submatch, out_sub);
  if ((cp >= SURROGATE_LO && cp <= SURROGATE_HI) || cp > UTF8_MAX_CP)
    return Error(REG_BADPAT);
  ByteSeqRange seq{};
  seq.len = static_cast<uint8_t>(encode_utf8(cp, seq.lo));
  seq.hi = seq.lo;
  RangeAccumulator acc;
  ErrorOr<bool> ok = emit_flat_seq(seq, pool, submatch, acc);
  if (!ok.has_value())
    return Error(ok.error());
  if (out_sub != nullptr)
    *out_sub = acc.sub;
  return acc.expr;
}

ErrorOr<ExprId> compile_utf8_range(char32_t lo, char32_t hi, ExprPool &pool,
                                   SubmatchTree *submatch,
                                   SubmatchId *out_sub) {
  if (lo < 0x80)
    lo = 0x80;
  if (hi > UTF8_MAX_CP)
    hi = UTF8_MAX_CP;
  if (lo > hi) {
    if (out_sub != nullptr && submatch != nullptr) {
      ErrorOr<SubmatchId> es = submatch->make_leaf_from_expr(EMPTY_SET_ID, pool);
      if (!es.has_value())
        return Error(es.error());
      *out_sub = *es;
    }
    return EMPTY_SET_ID;
  }

  // Partition [lo, hi] across UTF-8 byte-length bands, skipping UTF-16
  // surrogates (U+D800..U+DFFF).
  constexpr cpp::array<cpp::array<char32_t, 2>, 4> BANDS = {{
      {{0x80, 0x7FF}},
      {{0x800, 0xD7FF}},
      {{0xE000, 0xFFFF}},
      {{0x10000, UTF8_MAX_CP}},
  }};

  RangeAccumulator acc;
  for (const auto &band : BANDS) {
    const char32_t sub_lo = cpp::max(lo, band[0]);
    const char32_t sub_hi = cpp::min(hi, band[1]);
    if (sub_lo > sub_hi)
      continue;
    ErrorOr<bool> ok =
        emit_uniform_len_range(sub_lo, sub_hi, pool, submatch, acc);
    if (!ok.has_value())
      return Error(ok.error());
  }

  if (acc.expr == EMPTY_SET_ID) {
    if (out_sub != nullptr && submatch != nullptr) {
      ErrorOr<SubmatchId> es = submatch->make_leaf_from_expr(EMPTY_SET_ID, pool);
      if (!es.has_value())
        return Error(es.error());
      *out_sub = *es;
    }
    return EMPTY_SET_ID;
  }
  if (out_sub != nullptr)
    *out_sub = acc.sub;
  return acc.expr;
}

} // namespace regex
} // namespace LIBC_NAMESPACE_DECL
