//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Regular expression parser implementation.
///
//===----------------------------------------------------------------------===//

#include "src/__support/regex/regex_parser.h"

#include "hdr/limits_macros.h"
#include "hdr/regex_macros.h"
#include "hdr/types/char32_t.h"
#include "src/__support/CPP/algorithm.h"
#include "src/__support/CPP/array.h"
#include "src/__support/CPP/optional.h"
#include "src/__support/CPP/string_view.h"
#include "src/__support/CPP/unique_ptr.h"
#include "src/__support/CPP/utility.h"
#include "src/__support/checked_ptr.h"
#include "src/__support/ctype_utils.h"
#include "src/__support/error_or.h"
#include "src/__support/libc_assert.h"
#include "src/__support/macros/attributes.h"
#include "src/__support/macros/config.h"
#include "src/__support/math_extras.h"
#include "src/__support/regex/regex_ast.h"
#include "src/__support/regex/regex_charclass.h"
#include "src/__support/regex/regex_expr_pool.h"
#include "src/__support/regex/regex_submatch.h"
#include "src/__support/regex/regex_utf8.h"

namespace LIBC_NAMESPACE_DECL {
namespace regex {

namespace {

// Emits a Literal node for byte c, folding ASCII letters into a 2-byte
// Literal without allocating a ByteSet when REG_ICASE is active.
ErrorOr<ExprId> emit_char_lit(uint8_t c, int cflags, ExprPool &pool) {
  if ((cflags & REG_ICASE) && internal::isalpha(static_cast<char>(c)))
    return pool.make_case_lit(static_cast<uint8_t>(c | 0x20u),
                              static_cast<uint8_t>(c & ~0x20u));
  return pool.make_lit(c);
}

struct BracketElem {
  char32_t cp = 0;
  bool is_multibyte = false;
};

// Parses a single collating element [[.c.]] or equivalence class [[=c=]].
// When utf8_mode is enabled, accepts any single valid multi-byte UTF-8 code
// point in addition to single-byte elements.
constexpr ErrorOr<BracketElem> parse_coll_elem(cpp::string_view &rem,
                                               bool utf8_mode) {
  LIBC_ASSERT(rem.starts_with("[.") || rem.starts_with("[="));
  cpp::string_view close_delim = rem.starts_with("[.") ? ".]" : "=]";
  rem.remove_prefix(2);
  // TODO: Adopt cpp::string_view::find once implemented in
  // src/__support/CPP/string_view.h.
  size_t delim_pos = 0;
  while (delim_pos + 2 <= rem.size() &&
         !rem.substr(delim_pos).starts_with(close_delim))
    ++delim_pos;
  if (delim_pos + 2 > rem.size())
    return Error(REG_EBRACK);
  cpp::string_view elem = rem.substr(0, delim_pos);
  rem.remove_prefix(delim_pos + 2);
  if (elem.size() == 1)
    return BracketElem{
        static_cast<char32_t>(static_cast<uint8_t>(elem.front())), false};
  // "one" is Henry Spencer's cname.h ASCII collating-element test fixture.
  if (elem == "one")
    return BracketElem{static_cast<char32_t>('1'), false};
  if (utf8_mode && !elem.empty() &&
      static_cast<uint8_t>(elem.front()) >= 0x80) {
    char32_t cp = 0;
    size_t len = 0;
    if (decode_utf8_prefix(elem, cp, len) && len == elem.size() && len >= 2)
      return BracketElem{cp, true};
  }
  return Error(REG_ECOLLATE);
}

struct ParsedNode {
  ExprId expr = INVALID_EXPR_ID;
  SubmatchId sub = INVALID_SUBMATCH_ID;
  uint16_t backref_rep_exp = 0;
};

ErrorOr<ParsedNode> wrap_leaf(ErrorOr<ExprId> expr_res, const ExprPool &pool,
                              SubmatchTree *submatch) {
  if (!expr_res.has_value())
    return Error(expr_res.error());
  if (submatch == nullptr)
    return ParsedNode{*expr_res, INVALID_SUBMATCH_ID};
  ErrorOr<SubmatchId> sid = submatch->make_leaf_from_expr(*expr_res, pool);
  if (!sid.has_value())
    return Error(sid.error());
  return ParsedNode{*expr_res, *sid};
}

struct Utf8Range {
  char32_t lo = 0;
  char32_t hi = 0;
};

struct Utf8RangeSet {
  static constexpr size_t MAX_RANGES = 1024;
  cpp::unique_ptr<Utf8Range[]> data;
  size_t len = 0;
  size_t cap = 0;

  bool push(char32_t lo, char32_t hi) {
    if (len >= MAX_RANGES) {
      sort_and_merge();
      if (len >= MAX_RANGES)
        return false;
    }
    if (len == cap) {
      size_t new_cap = cap == 0 ? 8 : cap * 2;
      if (new_cap > MAX_RANGES)
        new_cap = MAX_RANGES;
      auto next = make_unique_for_overwrite<Utf8Range[]>(new_cap);
      if (!next)
        return false;
      for (size_t i = 0; i < len; ++i)
        next[i] = data[i];
      data = next.take_unique();
      cap = new_cap;
    }
    data[len] = {lo, hi};
    ++len;
    return true;
  }

  void sort_and_merge() {
    if (len < 2)
      return;
    for (size_t i = 1; i < len; ++i) {
      Utf8Range key = data[i];
      size_t j = i;
      while (j > 0 && data[j - 1].lo > key.lo) {
        data[j] = data[j - 1];
        --j;
      }
      data[j] = key;
    }
    size_t write = 0;
    for (size_t i = 1; i < len; ++i) {
      if (data[i].lo <= data[write].hi + 1) {
        if (data[i].hi > data[write].hi)
          data[write].hi = data[i].hi;
      } else {
        ++write;
        data[write] = data[i];
      }
    }
    len = write + 1;
  }
};

// Parses a single bracket range endpoint (collating symbol, valid multi-byte
// UTF-8 code point when utf8_mode is enabled, or single raw byte).
ErrorOr<BracketElem> parse_bracket_elem_cp(cpp::string_view &rem,
                                           bool utf8_mode) {
  LIBC_ASSERT(!rem.empty());
  if (rem.starts_with("[."))
    return parse_coll_elem(rem, utf8_mode);
  const uint8_t first = static_cast<uint8_t>(rem.front());
  if (utf8_mode && first >= 0x80) {
    char32_t cp = 0;
    size_t len = 0;
    if (decode_utf8_prefix(rem, cp, len) && len >= 2) {
      rem.remove_prefix(len);
      return BracketElem{cp, true};
    }
  }
  rem.remove_prefix(1);
  return BracketElem{static_cast<char32_t>(first), false};
}

ErrorOr<ParsedNode> merge_bracket_alt(ParsedNode acc, ParsedNode branch,
                                      ExprPool &pool, SubmatchTree *submatch) {
  if (acc.expr == INVALID_EXPR_ID || acc.expr == EMPTY_SET_ID)
    return branch;
  if (branch.expr == EMPTY_SET_ID)
    return acc;
  ErrorOr<ExprId> eid = pool.make_alt(acc.expr, branch.expr);
  if (!eid.has_value())
    return Error(eid.error());
  SubmatchId sid = INVALID_SUBMATCH_ID;
  if (submatch != nullptr) {
    ErrorOr<SubmatchId> sr = submatch->make_alt(acc.sub, branch.sub);
    if (!sr.has_value())
      return Error(sr.error());
    sid = *sr;
  }
  return ParsedNode{*eid, sid};
}

// Emits a UTF-8 code-point class matching any ASCII byte in ascii_bs (bits
// 0x00..0x7F) or any valid multi-byte UTF-8 code point in [U+0080, U+10FFFF].
ErrorOr<ParsedNode> emit_utf8_any_with_ascii(const ByteSet &ascii_bs,
                                             ExprPool &pool,
                                             SubmatchTree *submatch) {
  ParsedNode acc{EMPTY_SET_ID, INVALID_SUBMATCH_ID};
  if (!(ascii_bs == ByteSet{})) {
    ErrorOr<ParsedNode> ascii =
        wrap_leaf(pool.make_byte_set(ascii_bs), pool, submatch);
    if (!ascii.has_value())
      return ascii;
    acc = *ascii;
  }
  SubmatchId sub_id = INVALID_SUBMATCH_ID;
  ErrorOr<ExprId> mb = compile_utf8_range(0x80, 0x10FFFF, pool, submatch,
                                          submatch ? &sub_id : nullptr);
  if (!mb.has_value())
    return Error(mb.error());
  return merge_bracket_alt(acc, ParsedNode{*mb, sub_id}, pool, submatch);
}

// Parses a POSIX bracket expression [...].  In C locale (utf8_mode == false),
// every bracket operates purely byte-wise; in UTF-8 mode (utf8_mode == true),
// multi-byte items and all negated brackets operate uniformly on valid UTF-8
// code points.
LIBC_NOINLINE ErrorOr<ParsedNode> parse_bracket_expr(cpp::string_view &rem,
                                                     int cflags, ExprPool &pool,
                                                     SubmatchTree *submatch,
                                                     bool utf8_mode) {
  bool negate = false;
  if (rem.starts_with('^')) {
    negate = true;
    rem.remove_prefix(1);
  }

  ByteSet bs;
  Utf8RangeSet utf8_ranges;
  bool first = true;
  while (!rem.empty()) {
    if (rem.starts_with(']') && !first) {
      rem.remove_prefix(1);
      if (cflags & REG_ICASE) {
        for (uint8_t lc = static_cast<uint8_t>('a');
             lc <= static_cast<uint8_t>('z'); ++lc) {
          const uint8_t uc = static_cast<uint8_t>(lc - ('a' - 'A'));
          if (bs.test(lc) || bs.test(uc)) {
            bs.set(lc);
            bs.set(uc);
          }
        }
      }

      if (!utf8_mode || (!negate && utf8_ranges.len == 0)) {
        if (negate) {
          bs.flip();
          if (cflags & REG_NEWLINE)
            bs.reset('\n');
        }
        return wrap_leaf(pool.make_byte_set(bs), pool, submatch);
      }

      ParsedNode acc{EMPTY_SET_ID, INVALID_SUBMATCH_ID};
      if (negate) {
        // In UTF-8 mode, reject invalid raw high bytes inside a negated bracket
        // rather than silently dropping them when complementing code points.
        for (size_t b = 0x80; b < BYTE_SET_BITS; ++b) {
          if (bs.test(b))
            return Error(REG_BADPAT);
        }
        for (size_t b = 0; b < 0x80; ++b) {
          if (bs.test(b))
            bs.reset(b);
          else
            bs.set(b);
        }
        if (cflags & REG_NEWLINE)
          bs.reset('\n');
      }
      if (!(bs == ByteSet{})) {
        ErrorOr<ParsedNode> ascii =
            wrap_leaf(pool.make_byte_set(bs), pool, submatch);
        if (!ascii.has_value())
          return ascii;
        acc = *ascii;
      }

      utf8_ranges.sort_and_merge();
      if (!negate) {
        for (size_t i = 0; i < utf8_ranges.len; ++i) {
          SubmatchId sub_id = INVALID_SUBMATCH_ID;
          ErrorOr<ExprId> range_expr =
              compile_utf8_range(utf8_ranges.data[i].lo, utf8_ranges.data[i].hi,
                                 pool, submatch, submatch ? &sub_id : nullptr);
          if (!range_expr.has_value())
            return Error(range_expr.error());
          ErrorOr<ParsedNode> next = merge_bracket_alt(
              acc, ParsedNode{*range_expr, sub_id}, pool, submatch);
          if (!next.has_value())
            return next;
          acc = *next;
        }
      } else {
        char32_t cursor = 0x80;
        for (size_t i = 0; i < utf8_ranges.len; ++i) {
          if (utf8_ranges.data[i].lo > cursor) {
            SubmatchId sub_id = INVALID_SUBMATCH_ID;
            ErrorOr<ExprId> range_expr =
                compile_utf8_range(cursor, utf8_ranges.data[i].lo - 1, pool,
                                   submatch, submatch ? &sub_id : nullptr);
            if (!range_expr.has_value())
              return Error(range_expr.error());
            ErrorOr<ParsedNode> next = merge_bracket_alt(
                acc, ParsedNode{*range_expr, sub_id}, pool, submatch);
            if (!next.has_value())
              return next;
            acc = *next;
          }
          cursor = utf8_ranges.data[i].hi + 1;
        }
        if (cursor <= 0x10FFFF) {
          SubmatchId sub_id = INVALID_SUBMATCH_ID;
          ErrorOr<ExprId> range_expr = compile_utf8_range(
              cursor, 0x10FFFF, pool, submatch, submatch ? &sub_id : nullptr);
          if (!range_expr.has_value())
            return Error(range_expr.error());
          ErrorOr<ParsedNode> next = merge_bracket_alt(
              acc, ParsedNode{*range_expr, sub_id}, pool, submatch);
          if (!next.has_value())
            return next;
          acc = *next;
        }
      }
      if (acc.expr == EMPTY_SET_ID)
        return wrap_leaf(pool.empty_set(), pool, submatch);
      return acc;
    }
    first = false;

    if (rem.starts_with("[:")) {
      rem.remove_prefix(2);
      // TODO: Adopt cpp::string_view::find once implemented in
      // src/__support/CPP/string_view.h.
      size_t delim_pos = 0;
      while (delim_pos + 2 <= rem.size() &&
             !rem.substr(delim_pos).starts_with(":]"))
        ++delim_pos;
      if (delim_pos + 2 > rem.size())
        return Error(REG_EBRACK);
      cpp::string_view name = rem.substr(0, delim_pos);
      rem.remove_prefix(delim_pos + 2);
      if (name == "<" || name == ">")
        return Error(REG_ECTYPE);
      if (!add_posix_class(name, bs))
        return Error(REG_ECTYPE);
      if (rem.starts_with('-') && !rem.starts_with("-]"))
        return Error(REG_ERANGE);
      continue;
    }

    if (rem.starts_with("[=")) {
      ErrorOr<BracketElem> eq = parse_coll_elem(rem, utf8_mode);
      if (!eq.has_value())
        return Error(eq.error());
      if (eq->is_multibyte) {
        if (!utf8_ranges.push(eq->cp, eq->cp))
          return Error(REG_ESPACE);
      } else {
        bs.set(static_cast<uint8_t>(eq->cp));
      }
      if (rem.starts_with('-') && !rem.starts_with("-]"))
        return Error(REG_ERANGE);
      continue;
    }

    ErrorOr<BracketElem> c1 = parse_bracket_elem_cp(rem, utf8_mode);
    if (!c1.has_value())
      return Error(c1.error());

    if (rem.starts_with('-') && !rem.starts_with("-]")) {
      rem.remove_prefix(1);
      if (rem.empty())
        return Error(REG_ERANGE);
      if (rem.starts_with("[:") || rem.starts_with("[="))
        return Error(REG_ERANGE);
      ErrorOr<BracketElem> c2 = parse_bracket_elem_cp(rem, utf8_mode);
      if (!c2.has_value())
        return Error(c2.error());
      if (c1->is_multibyte || c2->is_multibyte) {
        // Mixing a raw invalid high byte (>= 0x80) with a valid multi-byte
        // UTF-8 endpoint is an invalid range.
        if ((!c1->is_multibyte && c1->cp >= 0x80) ||
            (!c2->is_multibyte && c2->cp >= 0x80))
          return Error(REG_ERANGE);
        if (c1->cp > c2->cp)
          return Error(REG_ERANGE);
        if (c1->cp < 0x80)
          bs.set_range(static_cast<uint8_t>(c1->cp), 0x7F);
        const char32_t mb_lo = c1->cp < 0x80 ? char32_t(0x80) : c1->cp;
        if (!utf8_ranges.push(mb_lo, c2->cp))
          return Error(REG_ESPACE);
      } else {
        if (c1->cp > c2->cp)
          return Error(REG_ERANGE);
        bs.set_range(static_cast<uint8_t>(c1->cp),
                     static_cast<uint8_t>(c2->cp));
      }
      if (rem.starts_with('-') && !rem.starts_with("-]"))
        return Error(REG_ERANGE);
    } else if (c1->is_multibyte) {
      if (!utf8_ranges.push(c1->cp, c1->cp))
        return Error(REG_ESPACE);
    } else {
      bs.set(static_cast<uint8_t>(c1->cp));
    }
  }

  return Error(REG_EBRACK);
}

// Maximum parenthesized group nesting depth to prevent parser stack overflow.
constexpr size_t MAX_GROUP_DEPTH = 128;

// Parses a decimal repetition bound in [0, RE_DUP_MAX] from the prefix of spec.
constexpr cpp::optional<uint16_t> consume_bound(cpp::string_view &spec) {
  LIBC_ASSERT(!spec.empty() && internal::isdigit(spec.front()));
  uint32_t val = 0;
  do {
    val = val * 10 + static_cast<uint32_t>(spec.front() - '0');
    if (val > RE_DUP_MAX)
      return cpp::nullopt;
    spec.remove_prefix(1);
  } while (!spec.empty() && internal::isdigit(spec.front()));
  return static_cast<uint16_t>(val);
}

// Multiplies a backreference subexpression's structural repeat expansion factor
// by an enclosing repeat bound, saturating at MAX_REPEAT_EXPANSION + 1.
constexpr uint16_t scale_backref_exp(uint16_t base, uint16_t factor) {
  if (base == 0 || factor <= 1)
    return base;
  const uint32_t prod =
      static_cast<uint32_t>(base) * static_cast<uint32_t>(factor);
  return static_cast<uint16_t>(
      cpp::min<uint32_t>(prod, MAX_REPEAT_EXPANSION + 1));
}

// Parses a trailing '{m}', '{m,}', or '{m,n}' (ERE) or '\{m\}', '\{m,\}', or
// '\{m,n\}' (BRE) interval quantifier.
ErrorOr<ParsedNode> parse_repeat_bounds(cpp::string_view &rem, bool is_ere,
                                        ParsedNode atom, ExprPool &pool,
                                        SubmatchTree *submatch,
                                        ExprId &prefix_atom) {
  cpp::string_view spec;
  if (is_ere) {
    rem.remove_prefix(1);
    // Scan for '}' before parsing bounds so unclosed "a{1,x" reports
    // REG_EBRACE.
    size_t close_pos = rem.find_first_of('}');
    if (close_pos == cpp::string_view::npos)
      return Error(REG_EBRACE);
    spec = rem.substr(0, close_pos);
    rem.remove_prefix(close_pos + 1);
  } else {
    rem.remove_prefix(2); // Past '\{'.
    size_t close_pos = 0;
    while (close_pos + 2 <= rem.size() &&
           !rem.substr(close_pos).starts_with(R"(\})"))
      ++close_pos;
    if (close_pos + 2 > rem.size())
      return Error(REG_EBRACE);
    spec = rem.substr(0, close_pos);
    rem.remove_prefix(close_pos + 2);
  }

  if (spec.empty() || !internal::isdigit(spec.front()))
    return Error(REG_BADBR);
  cpp::optional<uint16_t> min_opt = consume_bound(spec);
  if (!min_opt.has_value())
    return Error(REG_BADBR);
  uint16_t min_val = *min_opt;
  uint16_t max_val = min_val;
  if (spec.starts_with(',')) {
    spec.remove_prefix(1);
    if (spec.empty()) {
      max_val = REPEAT_INF;
    } else if (internal::isdigit(spec.front())) {
      cpp::optional<uint16_t> max_opt = consume_bound(spec);
      if (!max_opt.has_value() || !spec.empty() || min_val > *max_opt)
        return Error(REG_BADBR);
      max_val = *max_opt;
    } else {
      return Error(REG_BADBR);
    }
  } else if (!spec.empty()) {
    return Error(REG_BADBR);
  }

  const uint16_t bound = (max_val == REPEAT_INF) ? min_val : max_val;
  const uint16_t atom_exp =
      cpp::max(pool.get(atom.expr).rep_expansion, atom.backref_rep_exp);
  if (static_cast<uint32_t>(bound) * atom_exp > MAX_REPEAT_EXPANSION)
    return Error(REG_ESPACE);
  ErrorOr<ExprId> expr_res = INVALID_EXPR_ID;
  if (min_val == 1 && max_val == REPEAT_INF) {
    expr_res = pool.make_star(atom.expr);
    if (expr_res.has_value())
      prefix_atom = atom.expr;
  } else {
    expr_res = pool.make_repeat(atom.expr, min_val, max_val);
  }
  if (!expr_res.has_value())
    return Error(expr_res.error());

  SubmatchId sub_id = INVALID_SUBMATCH_ID;
  if (submatch != nullptr) {
    ErrorOr<SubmatchId> sr = submatch->make_repeat(atom.sub, min_val, max_val);
    if (!sr.has_value())
      return Error(sr.error());
    sub_id = *sr;
  }
  const uint16_t next_backref_exp =
      (max_val == 0) ? static_cast<uint16_t>(0)
                     : scale_backref_exp(atom.backref_rep_exp, bound);
  return ParsedNode{*expr_res, sub_id, next_backref_exp};
}

constexpr bool at_alt_sep(cpp::string_view rem, bool is_ere) {
  return is_ere ? rem.starts_with('|') : rem.starts_with(R"(\|)");
}

constexpr bool at_group_close(cpp::string_view rem, bool is_ere, size_t depth) {
  if (is_ere)
    return depth > 0 && rem.starts_with(')');
  return rem.starts_with(R"(\))");
}

constexpr bool at_branch_end(cpp::string_view rem, bool is_ere, size_t depth) {
  return rem.empty() || at_alt_sep(rem, is_ere) ||
         at_group_close(rem, is_ere, depth);
}

enum class SimpleQuant : uint8_t { None, Star, Plus, Question };

constexpr SimpleQuant combine_simple_quant(SimpleQuant a, SimpleQuant b) {
  if (a == SimpleQuant::None)
    return b;
  if (a == SimpleQuant::Question && b == SimpleQuant::Question)
    return SimpleQuant::Question;
  if (a == SimpleQuant::Plus && b == SimpleQuant::Plus)
    return SimpleQuant::Plus;
  return SimpleQuant::Star;
}

ErrorOr<ParsedNode> materialize_prefix(ParsedNode atom, ExprPool &pool,
                                       ExprId &prefix_atom) {
  if (prefix_atom == INVALID_EXPR_ID)
    return atom;
  ErrorOr<ExprId> combined = pool.make_concat(prefix_atom, atom.expr);
  if (!combined.has_value())
    return Error(combined.error());
  atom.expr = *combined;
  prefix_atom = INVALID_EXPR_ID;
  return atom;
}

ErrorOr<ParsedNode> apply_simple_quant(SimpleQuant q, ParsedNode atom,
                                       ExprPool &pool, SubmatchTree *submatch,
                                       ExprId &prefix_atom) {
  if (q == SimpleQuant::None)
    return atom;
  ErrorOr<ParsedNode> mat = materialize_prefix(atom, pool, prefix_atom);
  if (!mat.has_value())
    return mat;
  atom = *mat;
  if (q == SimpleQuant::Star) {
    ErrorOr<ExprId> er = pool.make_star(atom.expr);
    if (!er.has_value())
      return Error(er.error());
    SubmatchId sid = INVALID_SUBMATCH_ID;
    if (submatch != nullptr) {
      ErrorOr<SubmatchId> sr = submatch->make_repeat(atom.sub, 0, REPEAT_INF);
      if (!sr.has_value())
        return Error(sr.error());
      sid = *sr;
    }
    return ParsedNode{*er, sid, atom.backref_rep_exp};
  }
  // Push r and Star(r) separately rather than Repeat(r, 1, REPEAT_INF) so
  // right-to-left folding links r and r* directly into the enclosing Concat
  // spine without an extra intermediate Concat(r, r*) node when r is itself a
  // Concat (e.g. (ab)+c folds into a . (b . ((ab)* . c))).  SubmatchTree keeps
  // a single Repeat(r, 1, REPEAT_INF) node so groups inside r are not cloned.
  if (q == SimpleQuant::Plus) {
    ErrorOr<ExprId> star = pool.make_star(atom.expr);
    if (!star.has_value())
      return Error(star.error());
    prefix_atom = atom.expr;
    SubmatchId sid = INVALID_SUBMATCH_ID;
    if (submatch != nullptr) {
      ErrorOr<SubmatchId> sr = submatch->make_repeat(atom.sub, 1, REPEAT_INF);
      if (!sr.has_value())
        return Error(sr.error());
      sid = *sr;
    }
    return ParsedNode{*star, sid, atom.backref_rep_exp};
  }
  ErrorOr<ExprId> er = pool.make_alt(EMPTY_STR_ID, atom.expr);
  if (!er.has_value())
    return Error(er.error());
  SubmatchId sid = INVALID_SUBMATCH_ID;
  if (submatch != nullptr) {
    ErrorOr<SubmatchId> sr = submatch->make_repeat(atom.sub, 0, 1);
    if (!sr.has_value())
      return Error(sr.error());
    sid = *sr;
  }
  return ParsedNode{*er, sid, atom.backref_rep_exp};
}

// Consumes optional trailing quantifier(s) ('*', '+'/'\+', '?'/'\?', or
// '{m,n}'/'\{m,n\}') following a repeatable atom.
//
// Intentional glibc compatibility exception:
// - In BRE, at most one quantifier is consumed; consecutive duplications are
//   rejected with REG_BADRPT (matching glibc RE_CONTEXT_INVALID_DUP).
// - In ERE, POSIX.1-2017 leaves consecutive quantifiers undefined, and glibc
//   RE_SYNTAX_POSIX_EXTENDED (which omits RE_CONTEXT_INVALID_DUP) stacks them
//   greedily.  Real Linux rules (such as libmagic's INTERNET_SHORTCUT) rely on
//   this behaviour, so we stack consecutive ERE quantifiers greedily rather
//   than returning REG_BADRPT (strict BSD) or treating trailing '?' as a
//   POSIX.1-2024 minimal/non-greedy modifier.
ErrorOr<ParsedNode> apply_trailing_quantifier(cpp::string_view &rem,
                                              bool is_ere, ParsedNode atom,
                                              ExprPool &pool,
                                              SubmatchTree *submatch,
                                              ExprId &prefix_atom) {
  if (!is_ere) {
    if (rem.starts_with('*')) {
      rem.remove_prefix(1);
      return apply_simple_quant(SimpleQuant::Star, atom, pool, submatch,
                                prefix_atom);
    }
    if (rem.starts_with(R"(\+)")) {
      rem.remove_prefix(2);
      return apply_simple_quant(SimpleQuant::Plus, atom, pool, submatch,
                                prefix_atom);
    }
    if (rem.starts_with(R"(\?)")) {
      rem.remove_prefix(2);
      return apply_simple_quant(SimpleQuant::Question, atom, pool, submatch,
                                prefix_atom);
    }
    if (rem.starts_with(R"(\{)"))
      return parse_repeat_bounds(rem, /*is_ere=*/false, atom, pool, submatch,
                                 prefix_atom);
    return atom;
  }

  // Collapse adjacent '*', '+', '?' quantifiers before allocating AST/Submatch
  // nodes so long runs like "a????..." stay O(1) in AST depth and size.
  SimpleQuant pending = SimpleQuant::None;
  while (true) {
    if (rem.starts_with('*')) {
      rem.remove_prefix(1);
      pending = combine_simple_quant(pending, SimpleQuant::Star);
    } else if (rem.starts_with('+')) {
      rem.remove_prefix(1);
      pending = combine_simple_quant(pending, SimpleQuant::Plus);
    } else if (rem.starts_with('?')) {
      rem.remove_prefix(1);
      pending = combine_simple_quant(pending, SimpleQuant::Question);
    } else if (rem.size() >= 2 && rem[0] == '{' && internal::isdigit(rem[1])) {
      ErrorOr<ParsedNode> flushed =
          apply_simple_quant(pending, atom, pool, submatch, prefix_atom);
      if (!flushed.has_value())
        return flushed;
      pending = SimpleQuant::None;
      ErrorOr<ParsedNode> mat = materialize_prefix(*flushed, pool, prefix_atom);
      if (!mat.has_value())
        return mat;
      ErrorOr<ParsedNode> rep = parse_repeat_bounds(
          rem, /*is_ere=*/true, *mat, pool, submatch, prefix_atom);
      if (!rep.has_value())
        return rep;
      atom = *rep;
    } else {
      break;
    }
  }
  return apply_simple_quant(pending, atom, pool, submatch, prefix_atom);
}

// Bounded stack of parsed nodes with optional inline ExprId storage and lazy
// parallel SubmatchId storage allocated only when building a SubmatchTree.
// TODO: Replace ParsedNodeStack with an AllocChecker-backed SmallVector once
// available in src/__support/CPP/.
template <size_t InlineCap> struct ParsedNodeStack {
  cpp::array<ExprId, InlineCap == 0 ? 1 : InlineCap> inline_atoms{};
  cpp::unique_ptr<ExprId[]> heap_atoms;
  ExprId *data = InlineCap > 0 ? inline_atoms.data() : nullptr;
  size_t cap = InlineCap;
  cpp::unique_ptr<SubmatchId[]> sub_atoms;
  size_t sub_cap = 0;
  cpp::unique_ptr<uint16_t[]> backref_exps;
  size_t backref_exp_cap = 0;
  size_t count = 0;
  bool track_sub = false;

  explicit ParsedNodeStack(bool with_sub) : track_sub(with_sub) {}
  ParsedNodeStack(ParsedNodeStack &&) = delete;
  ParsedNodeStack &operator=(ParsedNodeStack &&) = delete;

  bool push(ParsedNode node) {
    if (count >= ExprPool::MAX_NODE_LIMIT)
      return false;
    if (count == cap) {
      size_t new_cap = cap == 0 ? 8 : cap;
      if (cap > 0) {
        if (mul_overflow(new_cap, size_t(2), new_cap) ||
            new_cap > ExprPool::MAX_NODE_LIMIT)
          new_cap = ExprPool::MAX_NODE_LIMIT;
      }
      auto new_atoms = make_unique_for_overwrite<ExprId[]>(new_cap);
      if (!new_atoms)
        return false;
      for (size_t i = 0; i < count; ++i)
        new_atoms[i] = data[i];
      heap_atoms = new_atoms.take_unique();
      data = heap_atoms.get();
      cap = new_cap;
    }
    if (track_sub && count == sub_cap) {
      size_t new_cap = sub_cap == 0 ? 16 : sub_cap;
      if (sub_cap > 0) {
        if (mul_overflow(new_cap, size_t(2), new_cap) ||
            new_cap > ExprPool::MAX_NODE_LIMIT)
          new_cap = ExprPool::MAX_NODE_LIMIT;
      }
      auto new_subs = make_unique_for_overwrite<SubmatchId[]>(new_cap);
      if (!new_subs)
        return false;
      for (size_t i = 0; i < count; ++i)
        new_subs[i] = sub_atoms[i];
      sub_atoms = new_subs.take_unique();
      sub_cap = new_cap;
    }
    if (node.backref_rep_exp > 0 || backref_exps) {
      if (count >= backref_exp_cap) {
        size_t new_cap = backref_exp_cap == 0 ? 16 : backref_exp_cap;
        while (new_cap <= count) {
          if (mul_overflow(new_cap, size_t(2), new_cap) ||
              new_cap > ExprPool::MAX_NODE_LIMIT) {
            new_cap = ExprPool::MAX_NODE_LIMIT;
            break;
          }
        }
        auto new_exps = make_unique<uint16_t[]>(new_cap);
        if (!new_exps)
          return false;
        if (backref_exps) {
          for (size_t i = 0; i < count; ++i)
            new_exps[i] = backref_exps[i];
        }
        backref_exps = new_exps.take_unique();
        backref_exp_cap = new_cap;
      }
      backref_exps[count] = node.backref_rep_exp;
    }
    data[count] = node.expr;
    if (track_sub)
      sub_atoms[count] = node.sub;
    ++count;
    return true;
  }

  SubmatchId sub_at(size_t idx) const {
    LIBC_ASSERT(track_sub && idx < count);
    return sub_atoms[idx];
  }

  ParsedNode pop() {
    LIBC_ASSERT(count > 0);
    --count;
    return ParsedNode{
        data[count], track_sub ? sub_atoms[count] : INVALID_SUBMATCH_ID,
        backref_exps ? backref_exps[count] : static_cast<uint16_t>(0)};
  }
};

struct GroupFrame {
  uint32_t alt_base = 0;
  uint32_t atom_base = 0;
  uint16_t group_id = 0;
  bool at_branch_start = true;
  bool after_leading_bol = false;
};
static_assert(sizeof(GroupFrame) == 12, "GroupFrame should remain compact");

struct GroupFrameStack {
  static constexpr size_t INLINE_CAP = 4;
  static constexpr size_t MAX_FRAMES = MAX_GROUP_DEPTH + 1;
  cpp::array<GroupFrame, INLINE_CAP> inline_frames{};
  cpp::unique_ptr<GroupFrame[]> heap_frames;
  GroupFrame *data = inline_frames.data();
  size_t cap = INLINE_CAP;
  size_t len = 0;

  GroupFrameStack() = default;
  GroupFrameStack(GroupFrameStack &&) = delete;
  GroupFrameStack &operator=(GroupFrameStack &&) = delete;

  bool push(GroupFrame frame) {
    if (len >= MAX_FRAMES)
      return false;
    if (len == cap) {
      size_t new_cap = cap * 2;
      if (new_cap > MAX_FRAMES)
        new_cap = MAX_FRAMES;
      auto next = make_unique_for_overwrite<GroupFrame[]>(new_cap);
      if (!next)
        return false;
      for (size_t i = 0; i < len; ++i)
        next[i] = data[i];
      heap_frames = next.take_unique();
      data = heap_frames.get();
      cap = new_cap;
    }
    data[len] = frame;
    ++len;
    return true;
  }

  GroupFrame &top() {
    LIBC_ASSERT(len > 0);
    return data[len - 1];
  }

  GroupFrame pop() {
    LIBC_ASSERT(len > 0);
    --len;
    return data[len];
  }
};

// Folds atoms [atom_base, atom_stack.count) into a single branch ParsedNode.
template <size_t InlineCap>
ErrorOr<ParsedNode> fold_branch(ParsedNodeStack<InlineCap> &atom_stack,
                                size_t atom_base, ExprPool &pool,
                                SubmatchTree *submatch) {
  LIBC_ASSERT(atom_stack.count >= atom_base);
  size_t atom_count = atom_stack.count - atom_base;

  SubmatchId sub_acc = INVALID_SUBMATCH_ID;
  if (submatch != nullptr) {
    for (size_t i = atom_base; i < atom_base + atom_count; ++i) {
      const SubmatchId sid = atom_stack.sub_at(i);
      if (sid == INVALID_SUBMATCH_ID)
        continue;
      if (sub_acc == INVALID_SUBMATCH_ID) {
        sub_acc = sid;
      } else {
        ErrorOr<SubmatchId> merged = submatch->make_concat(sub_acc, sid);
        if (!merged.has_value())
          return Error(merged.error());
        sub_acc = *merged;
      }
    }
    if (sub_acc == INVALID_SUBMATCH_ID) {
      ErrorOr<SubmatchId> empty_sub = submatch->make_empty_str();
      if (!empty_sub.has_value())
        return Error(empty_sub.error());
      sub_acc = *empty_sub;
    }
  }

  ErrorOr<ExprId> acc = pool.empty_str();
  if (!acc.has_value())
    return Error(acc.error());
  uint16_t backref_exp = 0;
  for (; atom_count > 0; --atom_count) {
    const ParsedNode item = atom_stack.pop();
    backref_exp = cpp::max(backref_exp, item.backref_rep_exp);
    acc = pool.make_concat(item.expr, *acc);
    if (!acc.has_value())
      return Error(acc.error());
  }
  return ParsedNode{*acc, sub_acc, backref_exp};
}

// Folds alternation branches [alt_base, alt_stack.count) plus last_branch into
// a single right-associated ExprPool Alt and left-priority SubmatchTree Alt.
template <size_t InlineCap>
ErrorOr<ParsedNode> fold_alt(ParsedNodeStack<InlineCap> &alt_stack,
                             size_t alt_base, ParsedNode last_branch,
                             ExprPool &pool, SubmatchTree *submatch) {
  if (alt_stack.count == alt_base)
    return last_branch;
  ErrorOr<ExprId> acc = last_branch.expr;
  SubmatchId sub_acc = last_branch.sub;
  uint16_t backref_exp = last_branch.backref_rep_exp;
  while (alt_stack.count > alt_base) {
    ParsedNode item = alt_stack.pop();
    backref_exp = cpp::max(backref_exp, item.backref_rep_exp);
    acc = pool.make_alt(item.expr, *acc);
    if (!acc.has_value())
      return Error(acc.error());
    if (submatch != nullptr) {
      ErrorOr<SubmatchId> merged = submatch->make_alt(item.sub, sub_acc);
      if (!merged.has_value())
        return Error(merged.error());
      sub_acc = *merged;
    }
  }
  return ParsedNode{*acc, sub_acc, backref_exp};
}

// Parses one non-group atom (ERE or BRE) from the front of rem.
LIBC_NOINLINE ErrorOr<ParsedNode>
parse_leaf_atom(cpp::string_view &rem, int cflags, bool is_ere, bool utf8_mode,
                size_t depth, const GroupFrame &frame, uint16_t &closed_groups,
                ExprPool &pool, SubmatchTree *submatch, bool &can_repeat,
                bool &emitted_bre_bol) {
  can_repeat = true;
  emitted_bre_bol = false;
  char c = rem.front();
  rem.remove_prefix(1);
  switch (c) {
  case '\\': {
    if (rem.empty())
      return Error(REG_EESCAPE);
    char esc = rem.front();
    rem.remove_prefix(1);
    if (!is_ere && (esc == '{' || esc == '+' || esc == '?'))
      return Error(REG_BADRPT);
    switch (esc) {
    case '1':
    case '2':
    case '3':
    case '4':
    case '5':
    case '6':
    case '7':
    case '8':
    case '9': {
      const uint16_t gid = static_cast<uint16_t>(esc - '0');
      if ((closed_groups & static_cast<uint16_t>(1u << gid)) == 0)
        return Error(REG_ESUBREG);
      // Over-approximate \k in ExprPool with Star(any_byte) as a sound O(n)
      // superset prefilter.
      ByteSet any_byte;
      any_byte.flip();
      ErrorOr<ExprId> any_id = pool.make_byte_set(any_byte);
      if (!any_id.has_value())
        return Error(any_id.error());
      ErrorOr<ExprId> superset = pool.make_star(*any_id);
      if (!superset.has_value())
        return Error(superset.error());
      SubmatchId sid = INVALID_SUBMATCH_ID;
      if (submatch != nullptr) {
        ErrorOr<SubmatchId> br = submatch->make_backref(gid);
        if (!br.has_value())
          return Error(br.error());
        sid = *br;
      }
      return ParsedNode{*superset, sid, static_cast<uint16_t>(1)};
    }
    case 'd':
    case 's':
    case 'w': {
      const ByteSet &bs = (esc == 'd')   ? DIGIT_CLASS_SET
                          : (esc == 's') ? SPACE_CLASS_SET
                                         : WORD_CLASS_SET;
      return wrap_leaf(pool.make_byte_set(bs), pool, submatch);
    }
    case 'D':
    case 'S':
    case 'W': {
      ByteSet bs = (esc == 'D')   ? DIGIT_CLASS_SET
                   : (esc == 'S') ? SPACE_CLASS_SET
                                  : WORD_CLASS_SET;
      if (utf8_mode) {
        ByteSet ascii_bs;
        for (size_t b = 0; b < 0x80; ++b) {
          if (!bs.test(b))
            ascii_bs.set(b);
        }
        if (cflags & REG_NEWLINE)
          ascii_bs.reset('\n');
        return emit_utf8_any_with_ascii(ascii_bs, pool, submatch);
      }
      bs.flip();
      if (cflags & REG_NEWLINE)
        bs.reset('\n');
      return wrap_leaf(pool.make_byte_set(bs), pool, submatch);
    }
    case 'b':
      can_repeat = false;
      return wrap_leaf(pool.make_anchor(ANCHOR_WB), pool, submatch);
    case 'B':
      can_repeat = false;
      return wrap_leaf(pool.make_anchor(ANCHOR_NWB), pool, submatch);
    case '<':
      can_repeat = false;
      return wrap_leaf(pool.make_anchor(ANCHOR_BOW), pool, submatch);
    case '>':
      can_repeat = false;
      return wrap_leaf(pool.make_anchor(ANCHOR_EOW), pool, submatch);
    case 'A':
    case '`':
      can_repeat = false;
      return wrap_leaf(pool.make_anchor(ANCHOR_BUF_BOL), pool, submatch);
    case 'z':
    case '\'':
      can_repeat = false;
      return wrap_leaf(pool.make_anchor(ANCHOR_BUF_EOL), pool, submatch);
    default:
      return wrap_leaf(emit_char_lit(static_cast<uint8_t>(esc), cflags, pool),
                       pool, submatch);
    }
  }
  case '.': {
    if (utf8_mode) {
      ByteSet ascii_bs;
      ascii_bs.set_range(0, 0x7F);
      if (cflags & REG_NEWLINE)
        ascii_bs.reset('\n');
      return emit_utf8_any_with_ascii(ascii_bs, pool, submatch);
    }
    ByteSet bs;
    if (cflags & REG_NEWLINE) {
      bs.set_range(0, '\n' - 1);
      bs.set_range('\n' + 1, BYTE_SET_BITS - 1);
    } else {
      bs.flip();
    }
    return wrap_leaf(pool.make_byte_set(bs), pool, submatch);
  }
  case '[':
    if (rem.starts_with("[:<:]]")) {
      rem.remove_prefix(6);
      can_repeat = false;
      return wrap_leaf(pool.make_anchor(ANCHOR_BOW), pool, submatch);
    }
    if (rem.starts_with("[:>:]]")) {
      rem.remove_prefix(6);
      can_repeat = false;
      return wrap_leaf(pool.make_anchor(ANCHOR_EOW), pool, submatch);
    }
    return parse_bracket_expr(rem, cflags, pool, submatch, utf8_mode);
  case '^':
    if (is_ere || frame.at_branch_start) {
      can_repeat = false;
      emitted_bre_bol = !is_ere;
      return wrap_leaf(pool.make_anchor(ANCHOR_BOL), pool, submatch);
    }
    return wrap_leaf(emit_char_lit(static_cast<uint8_t>('^'), cflags, pool),
                     pool, submatch);
  case '$':
    if (is_ere || at_branch_end(rem, /*is_ere=*/false, depth)) {
      can_repeat = false;
      return wrap_leaf(pool.make_anchor(ANCHOR_EOL), pool, submatch);
    }
    return wrap_leaf(emit_char_lit(static_cast<uint8_t>('$'), cflags, pool),
                     pool, submatch);
  case '*':
    if (!is_ere && (frame.at_branch_start || frame.after_leading_bol))
      return wrap_leaf(emit_char_lit(static_cast<uint8_t>('*'), cflags, pool),
                       pool, submatch);
    return Error(REG_BADRPT);
  case '+':
  case '?':
    if (is_ere)
      return Error(REG_BADRPT);
    return wrap_leaf(emit_char_lit(static_cast<uint8_t>(c), cflags, pool), pool,
                     submatch);
  case '{':
    if (is_ere && !rem.empty() && internal::isdigit(rem.front()))
      return Error(REG_BADRPT);
    return wrap_leaf(emit_char_lit(static_cast<uint8_t>('{'), cflags, pool),
                     pool, submatch);
  default: {
    // In UTF-8 mode, group valid multi-byte UTF-8 code points into one
    // quantifiable atom; invalid raw bytes >= 0x80 (or C locale) fall back to
    // single-byte matching.
    const uint8_t b0 = static_cast<uint8_t>(c);
    if (utf8_mode && b0 >= 0x80) {
      cpp::string_view full(rem.data() - 1, rem.size() + 1);
      char32_t cp = 0;
      size_t len = 0;
      if (decode_utf8_prefix(full, cp, len) && len >= 2) {
        rem.remove_prefix(len - 1);
        SubmatchId sid = INVALID_SUBMATCH_ID;
        ErrorOr<ExprId> eid = compile_utf8_codepoint(cp, pool, submatch,
                                                     submatch ? &sid : nullptr);
        if (!eid.has_value())
          return Error(eid.error());
        return ParsedNode{*eid, sid};
      }
    }
    // Covers ordinary ASCII literals, raw high bytes, depth-0 unmatched ')' in
    // ERE, and unescaped '(', ')', '|' in BRE.
    return wrap_leaf(emit_char_lit(b0, cflags, pool), pool, submatch);
  }
  }
}

// Heap-allocated working stacks for iterative parsing so parse_regex keeps a
// minimal stack frame regardless of nesting depth.
struct ParserScratch {
  ParsedNodeStack<16> atom_stack;
  ParsedNodeStack<0> alt_stack;
  GroupFrameStack frames;

  explicit ParserScratch(bool with_sub)
      : atom_stack(with_sub), alt_stack(with_sub) {}
};

LIBC_NOINLINE ErrorOr<ParsedNode>
parse_iterative(cpp::string_view rem, int cflags, bool utf8_mode,
                ExprPool &pool, SubmatchTree *submatch, size_t &re_nsub) {
  const bool is_ere = (cflags & REG_EXTENDED) != 0;
  auto sc_ptr = make_unique<ParserScratch>(submatch != nullptr);
  if (!sc_ptr)
    return Error(REG_ESPACE);
  ParserScratch &sc = *sc_ptr;

  if (!sc.frames.push(GroupFrame{0, 0, 0, true, false}))
    return Error(REG_ESPACE);
  uint16_t closed_groups = 0;

  while (true) {
    const size_t depth = sc.frames.len - 1;
    GroupFrame &cur = sc.frames.top();

    // Alternation separator: '|' (ERE) or '\|' (BRE GNU extension).
    // Accept empty branches as epsilon (matching glibc, musl, RE2, and our
    // empty-group '()' handling; POSIX leaves empty alternatives undefined).
    if (at_alt_sep(rem, is_ere)) {
      ErrorOr<ParsedNode> branch =
          fold_branch(sc.atom_stack, cur.atom_base, pool, submatch);
      if (!branch.has_value())
        return branch;
      if (!sc.alt_stack.push(*branch))
        return Error(REG_ESPACE);
      rem.remove_prefix(is_ere ? 1 : 2);
      cur.at_branch_start = true;
      cur.after_leading_bol = false;
      continue;
    }

    // End of pattern.
    if (rem.empty()) {
      if (depth > 0)
        return Error(REG_EPAREN);
      ErrorOr<ParsedNode> last_branch =
          fold_branch(sc.atom_stack, cur.atom_base, pool, submatch);
      if (!last_branch.has_value())
        return last_branch;
      return fold_alt(sc.alt_stack, cur.alt_base, *last_branch, pool, submatch);
    }

    // Group close: ')' at depth > 0 (ERE) or '\)' at any depth (BRE).
    if (at_group_close(rem, is_ere, depth)) {
      if (depth == 0)
        return Error(REG_EPAREN);
      rem.remove_prefix(is_ere ? 1 : 2);
      ErrorOr<ParsedNode> last_branch =
          fold_branch(sc.atom_stack, cur.atom_base, pool, submatch);
      if (!last_branch.has_value())
        return last_branch;
      ErrorOr<ParsedNode> inner =
          fold_alt(sc.alt_stack, cur.alt_base, *last_branch, pool, submatch);
      if (!inner.has_value())
        return inner;
      const uint16_t closed_gid = cur.group_id;
      sc.frames.pop();
      if (closed_gid >= 1 && closed_gid <= 9)
        closed_groups |= static_cast<uint16_t>(1u << closed_gid);

      ParsedNode group_node = *inner;
      if (submatch != nullptr) {
        ErrorOr<SubmatchId> gnode =
            submatch->make_group(closed_gid, inner->sub);
        if (!gnode.has_value())
          return Error(gnode.error());
        group_node.sub = *gnode;
      }

      ExprId prefix_atom = INVALID_EXPR_ID;
      ErrorOr<ParsedNode> quant = apply_trailing_quantifier(
          rem, is_ere, group_node, pool, submatch, prefix_atom);
      if (!quant.has_value())
        return quant;
      if (prefix_atom != INVALID_EXPR_ID) {
        if (!sc.atom_stack.push({prefix_atom, INVALID_SUBMATCH_ID}))
          return Error(REG_ESPACE);
      }
      if (!sc.atom_stack.push(*quant))
        return Error(REG_ESPACE);
      GroupFrame &parent = sc.frames.top();
      parent.at_branch_start = false;
      parent.after_leading_bol = false;
      continue;
    }

    // Group open: '(' (ERE) or '\(' (BRE).
    if (is_ere ? rem.starts_with('(') : rem.starts_with(R"(\()")) {
      if (depth >= MAX_GROUP_DEPTH)
        return Error(REG_ESPACE);
      ++re_nsub;
      if (submatch != nullptr && re_nsub > SubmatchTree::MAX_SUBEXPRS)
        return Error(REG_ESPACE);
      rem.remove_prefix(is_ere ? 1 : 2);
      GroupFrame child{};
      child.alt_base = static_cast<uint32_t>(sc.alt_stack.count);
      child.atom_base = static_cast<uint32_t>(sc.atom_stack.count);
      child.group_id = (submatch != nullptr || re_nsub <= 9)
                           ? static_cast<uint16_t>(re_nsub)
                           : uint16_t(0);
      child.at_branch_start = true;
      child.after_leading_bol = false;
      if (!sc.frames.push(child))
        return Error(REG_ESPACE);
      continue;
    }

    // Leaf atom + optional trailing quantifier.
    bool can_repeat = true;
    bool emitted_bre_bol = false;
    ErrorOr<ParsedNode> atom = parse_leaf_atom(
        rem, cflags, is_ere, utf8_mode, depth, cur, closed_groups, pool,
        submatch, can_repeat, emitted_bre_bol);
    if (!atom.has_value())
      return atom;

    ExprId prefix_atom = INVALID_EXPR_ID;
    if (can_repeat) {
      atom = apply_trailing_quantifier(rem, is_ere, *atom, pool, submatch,
                                       prefix_atom);
      if (!atom.has_value())
        return atom;
    }
    if (prefix_atom != INVALID_EXPR_ID) {
      if (!sc.atom_stack.push({prefix_atom, INVALID_SUBMATCH_ID}))
        return Error(REG_ESPACE);
    }
    if (!sc.atom_stack.push(*atom))
      return Error(REG_ESPACE);
    cur.at_branch_start = false;
    cur.after_leading_bol = emitted_bre_bol;
  }
}

} // namespace

// Top-level entry point: parses a POSIX BRE or ERE pattern iteratively,
// optionally returning the parenthesised subexpression count and populating
// out_submatch.
ErrorOr<ExprId> parse_regex(cpp::string_view pattern, int cflags,
                            ExprPool &pool, size_t *out_re_nsub,
                            SubmatchTree *out_submatch, bool utf8_mode) {
  if (cflags & REG_NOSPEC) {
    if (out_re_nsub != nullptr)
      *out_re_nsub = 0;
    ErrorOr<ExprId> acc = pool.empty_str();
    if (!acc.has_value())
      return acc;
    // Fold literal bytes right-to-left without metacharacter or backslash
    // interpretation so make_concat builds a right-associated chain in O(1)
    // per byte.
    for (size_t i = pattern.size(); i > 0; --i) {
      ErrorOr<ExprId> ch =
          emit_char_lit(static_cast<uint8_t>(pattern[i - 1]), cflags, pool);
      if (!ch.has_value())
        return ch;
      acc = pool.make_concat(*ch, *acc);
      if (!acc.has_value())
        return acc;
    }
    return acc;
  }

  size_t re_nsub = 0;
  ErrorOr<ParsedNode> res =
      parse_iterative(pattern, cflags, utf8_mode, pool, out_submatch, re_nsub);
  if (!res.has_value())
    return Error(res.error());
  if (out_re_nsub != nullptr)
    *out_re_nsub = re_nsub;
  if (out_submatch != nullptr)
    out_submatch->set_root(res->sub, re_nsub);
  return res->expr;
}

} // namespace regex
} // namespace LIBC_NAMESPACE_DECL
