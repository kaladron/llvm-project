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
#include "src/__support/CPP/array.h"
#include "src/__support/CPP/optional.h"
#include "src/__support/CPP/span.h"
#include "src/__support/CPP/string_view.h"
#include "src/__support/CPP/unique_ptr.h"
#include "src/__support/checked_ptr.h"
#include "src/__support/ctype_utils.h"
#include "src/__support/error_or.h"
#include "src/__support/libc_assert.h"
#include "src/__support/macros/config.h"
#include "src/__support/regex/regex_ast.h"
#include "src/__support/regex/regex_charclass.h"
#include "src/__support/regex/regex_expr_pool.h"
#include "src/__support/regex/regex_submatch.h"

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

// Returns true for backslash escape sequences that represent backreferences or
// boundary assertions rather than escaped literal characters.
constexpr bool is_unimplemented_ere_escape(char c) {
  switch (c) {
  case '1':
  case '2':
  case '3':
  case '4':
  case '5':
  case '6':
  case '7':
  case '8':
  case '9':
  case 'b':
  case 'B':
  case '<':
  case '>':
  case 'A':
  case 'Z':
  case 'z':
  case '`':
  case '\'':
    return true;
  default:
    return false;
  }
}

// Parses a single collating element [[.c.]] or equivalence class [[=c=]].
constexpr ErrorOr<uint8_t> parse_coll_elem(cpp::string_view &rem) {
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
    return static_cast<uint8_t>(elem.front());
  // "one" is Henry Spencer's cname.h ASCII collating-element test fixture.
  if (elem == "one")
    return static_cast<uint8_t>('1');
  return Error(REG_ECOLLATE);
}

// Parses a single bracket range endpoint (collating symbol or single byte).
constexpr ErrorOr<uint8_t> parse_bracket_elem(cpp::string_view &rem) {
  LIBC_ASSERT(!rem.empty());
  if (rem.starts_with("[."))
    return parse_coll_elem(rem);
  uint8_t c = static_cast<uint8_t>(rem.front());
  rem.remove_prefix(1);
  return c;
}

// Parses a POSIX bracket expression [...], returning a ByteSet node.
ErrorOr<ExprId> parse_bracket_expr(cpp::string_view &rem, int cflags,
                                   ExprPool &pool) {
  bool negate = false;
  if (rem.starts_with('^')) {
    negate = true;
    rem.remove_prefix(1);
  }

  ByteSet bs;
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
      if (negate) {
        bs.flip();
        if (cflags & REG_NEWLINE)
          bs.reset('\n');
      }
      return pool.make_byte_set(bs);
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
        return Error(REG_BADPAT);
      if (!add_posix_class(name, bs))
        return Error(REG_ECTYPE);
      if (rem.starts_with('-') && !rem.starts_with("-]"))
        return Error(REG_ERANGE);
      continue;
    }

    if (rem.starts_with("[=")) {
      ErrorOr<uint8_t> eq = parse_coll_elem(rem);
      if (!eq.has_value())
        return Error(eq.error());
      bs.set(*eq);
      if (rem.starts_with('-') && !rem.starts_with("-]"))
        return Error(REG_ERANGE);
      continue;
    }

    ErrorOr<uint8_t> c1 = parse_bracket_elem(rem);
    if (!c1.has_value())
      return Error(c1.error());

    if (rem.starts_with('-') && !rem.starts_with("-]")) {
      rem.remove_prefix(1);
      if (rem.empty())
        return Error(REG_ERANGE);
      if (rem.starts_with("[:") || rem.starts_with("[="))
        return Error(REG_ERANGE);
      ErrorOr<uint8_t> c2 = parse_bracket_elem(rem);
      if (!c2.has_value())
        return Error(c2.error());
      if (*c1 > *c2)
        return Error(REG_ERANGE);
      bs.set_range(*c1, *c2);
      if (rem.starts_with('-') && !rem.starts_with("-]"))
        return Error(REG_ERANGE);
    } else {
      bs.set(*c1);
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

struct ParsedNode {
  ExprId expr = INVALID_EXPR_ID;
  SubmatchId sub = INVALID_SUBMATCH_ID;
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

// Parses a trailing '{m}', '{m,}', or '{m,n}' interval quantifier after '{' has
// been matched with a leading digit.
ErrorOr<ParsedNode> parse_repeat_bounds(cpp::string_view &rem, ParsedNode atom,
                                        ExprPool &pool, SubmatchTree *submatch,
                                        ExprId &prefix_atom) {
  rem.remove_prefix(1);
  // Scan for '}' before parsing bounds so unclosed "a{1,x" reports REG_EBRACE.
  size_t close_pos = rem.find_first_of('}');
  if (close_pos == cpp::string_view::npos)
    return Error(REG_EBRACE);
  cpp::string_view spec = rem.substr(0, close_pos);
  rem.remove_prefix(close_pos + 1);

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

  uint16_t bound = (max_val == REPEAT_INF) ? min_val : max_val;
  if (static_cast<uint32_t>(bound) * pool.get(atom.expr).rep_expansion >
      MAX_REPEAT_EXPANSION)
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
  return ParsedNode{*expr_res, sub_id};
}

struct ParsedAtomStack;

ErrorOr<ParsedNode> parse_alt(cpp::string_view &rem, int cflags, ExprPool &pool,
                              SubmatchTree *submatch, size_t depth,
                              size_t &re_nsub, ParsedAtomStack &stack);

// Parses a single ERE atom and an optional trailing '*', '+', '?', or '{m,n}'
// quantifier.
ErrorOr<ParsedNode>
parse_quantified_atom(cpp::string_view &rem, int cflags, ExprPool &pool,
                      SubmatchTree *submatch, size_t depth, size_t &re_nsub,
                      ParsedAtomStack &stack, ExprId &prefix_atom) {
  char c = rem.front();
  rem.remove_prefix(1);
  ErrorOr<ParsedNode> atom = ParsedNode{};
  bool can_repeat = true;
  switch (c) {
  case '\\': {
    if (rem.empty())
      return Error(REG_EESCAPE);
    c = rem.front();
    rem.remove_prefix(1);
    switch (c) {
    case 'd':
    case 's':
    case 'w': {
      const ByteSet &bs = (c == 'd')   ? DIGIT_CLASS_SET
                          : (c == 's') ? SPACE_CLASS_SET
                                       : WORD_CLASS_SET;
      atom = wrap_leaf(pool.make_byte_set(bs), pool, submatch);
      break;
    }
    case 'D':
    case 'S':
    case 'W': {
      ByteSet bs = (c == 'D')   ? DIGIT_CLASS_SET
                   : (c == 'S') ? SPACE_CLASS_SET
                                : WORD_CLASS_SET;
      bs.flip();
      if (cflags & REG_NEWLINE)
        bs.reset('\n');
      atom = wrap_leaf(pool.make_byte_set(bs), pool, submatch);
      break;
    }
    default:
      if (is_unimplemented_ere_escape(c))
        return Error(REG_BADPAT);
      atom = wrap_leaf(emit_char_lit(static_cast<uint8_t>(c), cflags, pool),
                       pool, submatch);
      break;
    }
    break;
  }
  case '.': {
    ByteSet bs;
    if (cflags & REG_NEWLINE) {
      bs.set_range(0, '\n' - 1);
      bs.set_range('\n' + 1, BYTE_SET_BITS - 1);
    } else {
      bs.flip();
    }
    atom = wrap_leaf(pool.make_byte_set(bs), pool, submatch);
    break;
  }
  case '^':
    atom = wrap_leaf(pool.make_anchor(ANCHOR_BOL), pool, submatch);
    can_repeat = false;
    break;
  case '$':
    atom = wrap_leaf(pool.make_anchor(ANCHOR_EOL), pool, submatch);
    can_repeat = false;
    break;
  // Valid postfix '*', '+', '?', or '{m,n}' is consumed after a repeatable
  // atom below; reaching a quantifier at the start of an atom means it has no
  // preceding repeatable atom (e.g. "*a", "^*", or doubled "a**").
  case '*':
  case '+':
  case '?':
    return Error(REG_BADRPT);
  case '{':
    if (!rem.empty() && internal::isdigit(rem.front()))
      return Error(REG_BADRPT);
    atom = wrap_leaf(emit_char_lit(static_cast<uint8_t>('{'), cflags, pool),
                     pool, submatch);
    break;
  case '[':
    atom = wrap_leaf(parse_bracket_expr(rem, cflags, pool), pool, submatch);
    break;
  case '(': {
    if (depth >= MAX_GROUP_DEPTH)
      return Error(REG_ESPACE);
    ++re_nsub;
    if (submatch != nullptr && re_nsub > SubmatchTree::MAX_SUBEXPRS)
      return Error(REG_ESPACE);
    const uint16_t group_id = static_cast<uint16_t>(re_nsub);
    ErrorOr<ParsedNode> inner =
        parse_alt(rem, cflags, pool, submatch, depth + 1, re_nsub, stack);
    if (!inner.has_value())
      return inner;
    if (!rem.starts_with(')'))
      return Error(REG_EPAREN);
    rem.remove_prefix(1);
    if (submatch != nullptr) {
      ErrorOr<SubmatchId> gnode = submatch->make_group(group_id, inner->sub);
      if (!gnode.has_value())
        return Error(gnode.error());
      atom = ParsedNode{inner->expr, *gnode};
    } else {
      atom = inner;
    }
    break;
  }
  case ')':
    // At depth 0, unmatched ')' is treated as a literal character per
    // POSIX.1-2024 9.4.3.  At depth > 0, parse_concat stops before ')'.
    atom = wrap_leaf(emit_char_lit(static_cast<uint8_t>(')'), cflags, pool),
                     pool, submatch);
    break;
  default:
    atom = wrap_leaf(emit_char_lit(static_cast<uint8_t>(c), cflags, pool), pool,
                     submatch);
    break;
  }

  if (!atom.has_value() || !can_repeat)
    return atom;
  if (rem.starts_with('*')) {
    rem.remove_prefix(1);
    ErrorOr<ExprId> er = pool.make_star(atom->expr);
    if (!er.has_value())
      return Error(er.error());
    SubmatchId sid = INVALID_SUBMATCH_ID;
    if (submatch != nullptr) {
      ErrorOr<SubmatchId> sr = submatch->make_repeat(atom->sub, 0, REPEAT_INF);
      if (!sr.has_value())
        return Error(sr.error());
      sid = *sr;
    }
    return ParsedNode{*er, sid};
  }
  // Push r and Star(r) separately rather than Repeat(r, 1, REPEAT_INF) so
  // right-to-left folding links r and r* directly into the enclosing Concat
  // spine without an extra intermediate Concat(r, r*) node when r is itself a
  // Concat (e.g. (ab)+c folds into a . (b . ((ab)* . c))).  SubmatchTree keeps
  // a single Repeat(r, 1, REPEAT_INF) node so groups inside r are not cloned.
  if (rem.starts_with('+')) {
    rem.remove_prefix(1);
    ErrorOr<ExprId> star = pool.make_star(atom->expr);
    if (!star.has_value())
      return Error(star.error());
    prefix_atom = atom->expr;
    SubmatchId sid = INVALID_SUBMATCH_ID;
    if (submatch != nullptr) {
      ErrorOr<SubmatchId> sr = submatch->make_repeat(atom->sub, 1, REPEAT_INF);
      if (!sr.has_value())
        return Error(sr.error());
      sid = *sr;
    }
    return ParsedNode{*star, sid};
  }
  if (rem.starts_with('?')) {
    rem.remove_prefix(1);
    ErrorOr<ExprId> er = pool.make_alt(EMPTY_STR_ID, atom->expr);
    if (!er.has_value())
      return Error(er.error());
    SubmatchId sid = INVALID_SUBMATCH_ID;
    if (submatch != nullptr) {
      ErrorOr<SubmatchId> sr = submatch->make_repeat(atom->sub, 0, 1);
      if (!sr.has_value())
        return Error(sr.error());
      sid = *sr;
    }
    return ParsedNode{*er, sid};
  }
  if (rem.size() >= 2 && rem[0] == '{' && internal::isdigit(rem[1]))
    return parse_repeat_bounds(rem, *atom, pool, submatch, prefix_atom);
  return atom;
}

// Shared stack of parsed nodes across recursive parse_alt and parse_concat
// frames.  Keeps a 64-element (256-byte) inline ExprId buffer on the top-level
// parse_ere frame, spilling to the heap only for larger patterns, and allocates
// parallel SubmatchId storage only when building a SubmatchTree.
// TODO: Replace ParsedAtomStack with an AllocChecker-backed SmallVector once
// available in src/__support/CPP/.
struct ParsedAtomStack {
  static constexpr size_t INLINE_ATOM_COUNT = 64;
  cpp::array<ExprId, INLINE_ATOM_COUNT> inline_atoms{};
  cpp::unique_ptr<ExprId[]> heap_atoms;
  cpp::span<ExprId> atoms{inline_atoms};
  cpp::unique_ptr<SubmatchId[]> sub_atoms;
  size_t sub_cap = 0;
  size_t count = 0;
  bool track_sub = false;

  explicit ParsedAtomStack(bool with_sub) : track_sub(with_sub) {}
  // `atoms` may point into `inline_atoms`, so the implicit move operations
  // would leave the destination pointing into the source.
  ParsedAtomStack(ParsedAtomStack &&) = delete;
  ParsedAtomStack &operator=(ParsedAtomStack &&) = delete;

  bool push(ParsedNode node) {
    if (count >= ExprPool::MAX_NODE_LIMIT)
      return false;
    if (count == atoms.size()) {
      size_t new_cap = atoms.size() * 2;
      auto new_atoms = make_unique_for_overwrite<ExprId[]>(new_cap);
      if (!new_atoms)
        return false;
      for (size_t i = 0; i < count; ++i)
        new_atoms[i] = atoms[i];
      heap_atoms = new_atoms.take_unique();
      atoms = cpp::span<ExprId>(heap_atoms.get(), new_cap);
    }
    if (track_sub && count == sub_cap) {
      size_t new_cap = sub_cap == 0 ? INLINE_ATOM_COUNT : sub_cap * 2;
      auto new_subs = make_unique_for_overwrite<SubmatchId[]>(new_cap);
      if (!new_subs)
        return false;
      for (size_t i = 0; i < count; ++i)
        new_subs[i] = sub_atoms[i];
      sub_atoms = new_subs.take_unique();
      sub_cap = new_cap;
    }
    atoms[count] = node.expr;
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
    return ParsedNode{atoms[count],
                      track_sub ? sub_atoms[count] : INVALID_SUBMATCH_ID};
  }
};

// Parses a single concatenation branch (sequence of quantified atoms).
ErrorOr<ParsedNode> parse_concat(cpp::string_view &rem, int cflags,
                                 ExprPool &pool, SubmatchTree *submatch,
                                 size_t depth, size_t &re_nsub,
                                 ParsedAtomStack &stack) {
  // Collect quantified atoms for this branch on the shared stack, then fold
  // SubmatchTree left-to-right (POSIX left-associative) and ExprPool
  // right-to-left (right-associative canonical form).
  const size_t base = stack.count;
  size_t atom_count = 0;
  while (!rem.empty() && !rem.starts_with('|') &&
         !(depth > 0 && rem.starts_with(')'))) {
    ExprId prefix_atom = INVALID_EXPR_ID;
    ErrorOr<ParsedNode> atom = parse_quantified_atom(
        rem, cflags, pool, submatch, depth, re_nsub, stack, prefix_atom);
    if (!atom.has_value())
      return atom;
    if (prefix_atom != INVALID_EXPR_ID) {
      if (!stack.push({prefix_atom, INVALID_SUBMATCH_ID}))
        return Error(REG_ESPACE);
      ++atom_count;
    }
    if (!stack.push(*atom))
      return Error(REG_ESPACE);
    ++atom_count;
  }

  SubmatchId sub_acc = INVALID_SUBMATCH_ID;
  if (submatch != nullptr) {
    for (size_t i = base; i < base + atom_count; ++i) {
      const SubmatchId sid = stack.sub_at(i);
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
  for (; atom_count > 0; --atom_count) {
    acc = pool.make_concat(stack.pop().expr, *acc);
    if (!acc.has_value())
      return Error(acc.error());
  }
  return ParsedNode{*acc, sub_acc};
}

// Parses an alternation expression (branches separated by '|').
ErrorOr<ParsedNode> parse_alt(cpp::string_view &rem, int cflags, ExprPool &pool,
                              SubmatchTree *submatch, size_t depth,
                              size_t &re_nsub, ParsedAtomStack &stack) {
  if (rem.starts_with('|'))
    return Error(REG_BADPAT);

  ErrorOr<ParsedNode> first =
      parse_concat(rem, cflags, pool, submatch, depth, re_nsub, stack);
  if (!first.has_value() || !rem.starts_with('|'))
    return first;
  if (!stack.push(*first))
    return Error(REG_ESPACE);
  size_t branch_count = 1;

  while (rem.starts_with('|')) {
    rem.remove_prefix(1);
    if (rem.empty() || rem.starts_with('|') ||
        (depth > 0 && rem.starts_with(')')))
      return Error(REG_BADPAT);

    ErrorOr<ParsedNode> branch =
        parse_concat(rem, cflags, pool, submatch, depth, re_nsub, stack);
    if (!branch.has_value())
      return branch;
    if (!stack.push(*branch))
      return Error(REG_ESPACE);
    ++branch_count;
  }

  // Fold alternation branches right-to-left so right-associative sorted
  // make_alt stays O(1) per branch and SubmatchTree preserves left-to-right
  // branch priority order.
  ErrorOr<ExprId> acc = EMPTY_SET_ID;
  SubmatchId sub_acc = INVALID_SUBMATCH_ID;
  for (; branch_count > 0; --branch_count) {
    ParsedNode item = stack.pop();
    acc = pool.make_alt(item.expr, *acc);
    if (!acc.has_value())
      return Error(acc.error());
    if (submatch != nullptr) {
      if (sub_acc == INVALID_SUBMATCH_ID) {
        sub_acc = item.sub;
      } else {
        ErrorOr<SubmatchId> merged = submatch->make_alt(item.sub, sub_acc);
        if (!merged.has_value())
          return Error(merged.error());
        sub_acc = *merged;
      }
    }
  }
  return ParsedNode{*acc, sub_acc};
}

} // namespace

// Top-level entry point: parses an ERE pattern starting from alternation at
// depth 0, optionally returning the parenthesised subexpression count and
// populating out_submatch.
ErrorOr<ExprId> parse_ere(cpp::string_view pattern, int cflags, ExprPool &pool,
                          size_t *out_re_nsub, SubmatchTree *out_submatch) {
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

  cpp::string_view rem = pattern;
  size_t re_nsub = 0;
  ParsedAtomStack stack(out_submatch != nullptr);
  ErrorOr<ParsedNode> res =
      parse_alt(rem, cflags, pool, out_submatch, /*depth=*/0, re_nsub, stack);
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
