//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Independent bitmask-reachability POSIX leftmost-longest reference oracle for
/// differential regex testing on short inputs (length <= 8).
///
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIBC_TEST_SRC___SUPPORT_REGEX_REFERENCE_MATCHER_H
#define LLVM_LIBC_TEST_SRC___SUPPORT_REGEX_REFERENCE_MATCHER_H

#include "hdr/regex_macros.h"
#include "hdr/stdint_proxy.h"
#include "hdr/types/size_t.h"
#include "src/__support/CPP/array.h"
#include "src/__support/CPP/string_view.h"
#include "src/__support/ctype_utils.h"
#include "src/__support/macros/config.h"

namespace LIBC_NAMESPACE_DECL {
namespace regex {
namespace testing {

struct RefSpan {
  bool matched = false;
  size_t start = 0;
  size_t end = 0;
};

// Minimal textbook ERE parser + exact 9-bit boundary-position reachability
// evaluator for inputs of length <= 8 (zero heap allocation, independent of
// ExprPool, regex_parser, and regex_matcher).
class ReferenceMatcher {
  static constexpr size_t MAX_LEN = 8;
  static constexpr size_t MAX_NODES = 128;

  enum class Kind : uint8_t {
    EmptyStr,
    Literal,
    Dot,
    CharSet,
    AnchorBol,
    AnchorEol,
    AnchorWb,
    AnchorNwb,
    Concat,
    Alt,
    Repeat,
  };

  struct Node {
    Kind kind = Kind::EmptyStr;
    uint8_t ch = 0;
    uint16_t a = 0;
    uint16_t b = 0;
    uint8_t min_rep = 0;
    uint8_t max_rep = 0; // 255 == unbounded
    uint8_t set_mask = 0; // bit 0:'a', 1:'b', 2:'c', 3:' ', 4:'\n', 7:negated
  };

  cpp::array<Node, MAX_NODES> nodes{};
  size_t count = 0;
  int cflags = 0;
  uint16_t root = 0;
  bool valid = false;

  static constexpr bool is_word(uint8_t c) {
    return internal::isalnum(static_cast<char>(c)) || c == '_';
  }

  static constexpr uint8_t char_bit(uint8_t c, bool icase) {
    if (icase)
      c = static_cast<uint8_t>(internal::tolower(static_cast<char>(c)));
    switch (c) {
    case 'a':
      return 1u << 0;
    case 'b':
      return 1u << 1;
    case 'c':
      return 1u << 2;
    case ' ':
      return 1u << 3;
    case '\n':
      return 1u << 4;
    case 'A':
      return 1u << 5;
    default:
      return 0;
    }
  }

  bool add_node(Node n, uint16_t &out) {
    if (count >= MAX_NODES)
      return false;
    out = static_cast<uint16_t>(count);
    nodes[count] = n;
    ++count;
    return true;
  }

  bool parse_atom(cpp::string_view &rem, uint16_t &out, bool &can_repeat) {
    can_repeat = true;
    if (rem.empty())
      return false;
    const char c = rem.front();
    rem.remove_prefix(1);
    Node n{};
    if (c == '.') {
      n.kind = Kind::Dot;
      return add_node(n, out);
    }
    if (c == '^') {
      n.kind = Kind::AnchorBol;
      can_repeat = false;
      return add_node(n, out);
    }
    if (c == '$') {
      n.kind = Kind::AnchorEol;
      can_repeat = false;
      return add_node(n, out);
    }
    if (c == '\\') {
      if (rem.empty())
        return false;
      const char esc = rem.front();
      rem.remove_prefix(1);
      if (esc == 'b') {
        n.kind = Kind::AnchorWb;
        can_repeat = false;
        return add_node(n, out);
      }
      if (esc == 'B') {
        n.kind = Kind::AnchorNwb;
        can_repeat = false;
        return add_node(n, out);
      }
      n.kind = Kind::Literal;
      n.ch = static_cast<uint8_t>(esc);
      return add_node(n, out);
    }
    if (c == '[') {
      n.kind = Kind::CharSet;
      if (rem.starts_with('^')) {
        n.set_mask |= 0x80u;
        rem.remove_prefix(1);
      }
      while (!rem.empty() && !rem.starts_with(']')) {
        const uint8_t ch = static_cast<uint8_t>(rem.front());
        rem.remove_prefix(1);
        n.set_mask |= char_bit(ch, (cflags & REG_ICASE) != 0);
      }
      if (!rem.starts_with(']'))
        return false;
      rem.remove_prefix(1);
      return add_node(n, out);
    }
    if (c == '(') {
      if (!parse_alt(rem, out))
        return false;
      if (!rem.starts_with(')'))
        return false;
      rem.remove_prefix(1);
      return true;
    }
    n.kind = Kind::Literal;
    n.ch = static_cast<uint8_t>(c);
    return add_node(n, out);
  }

  bool parse_quant(cpp::string_view &rem, uint16_t &out) {
    bool can_repeat = true;
    if (!parse_atom(rem, out, can_repeat))
      return false;
    if (rem.empty() || !can_repeat)
      return true;
    uint8_t lo = 0;
    uint8_t hi = 0;
    if (rem.starts_with('*')) {
      rem.remove_prefix(1);
      lo = 0;
      hi = 255;
    } else if (rem.starts_with('+')) {
      rem.remove_prefix(1);
      lo = 1;
      hi = 255;
    } else if (rem.starts_with('?')) {
      rem.remove_prefix(1);
      lo = 0;
      hi = 1;
    } else if (rem.starts_with('{')) {
      rem.remove_prefix(1);
      if (rem.empty() || !internal::isdigit(rem.front()))
        return false;
      lo = static_cast<uint8_t>(rem.front() - '0');
      rem.remove_prefix(1);
      hi = lo;
      if (rem.starts_with(',')) {
        rem.remove_prefix(1);
        if (rem.starts_with('}')) {
          hi = 255;
        } else if (!rem.empty() && internal::isdigit(rem.front())) {
          hi = static_cast<uint8_t>(rem.front() - '0');
          rem.remove_prefix(1);
        } else {
          return false;
        }
      }
      if (!rem.starts_with('}'))
        return false;
      rem.remove_prefix(1);
    } else {
      return true;
    }
    Node r{};
    r.kind = Kind::Repeat;
    r.a = out;
    r.min_rep = lo;
    r.max_rep = hi;
    return add_node(r, out);
  }

  bool parse_concat(cpp::string_view &rem, uint16_t &out) {
    if (rem.empty() || rem.starts_with('|') || rem.starts_with(')')) {
      Node e{};
      e.kind = Kind::EmptyStr;
      return add_node(e, out);
    }
    if (!parse_quant(rem, out))
      return false;
    while (!rem.empty() && !rem.starts_with('|') && !rem.starts_with(')')) {
      uint16_t rhs = 0;
      if (!parse_quant(rem, rhs))
        return false;
      Node c{};
      c.kind = Kind::Concat;
      c.a = out;
      c.b = rhs;
      if (!add_node(c, out))
        return false;
    }
    return true;
  }

  bool parse_alt(cpp::string_view &rem, uint16_t &out) {
    if (!parse_concat(rem, out))
      return false;
    while (rem.starts_with('|')) {
      rem.remove_prefix(1);
      uint16_t rhs = 0;
      if (!parse_concat(rem, rhs))
        return false;
      Node a{};
      a.kind = Kind::Alt;
      a.a = out;
      a.b = rhs;
      if (!add_node(a, out))
        return false;
    }
    return true;
  }

  uint16_t reach(uint16_t idx, size_t pos, cpp::string_view input,
                 int eflags) const {
    const Node &n = nodes[idx];
    const size_t len = input.size();
    switch (n.kind) {
    case Kind::EmptyStr:
      return static_cast<uint16_t>(1u << pos);
    case Kind::Literal: {
      if (pos >= len)
        return 0;
      const uint8_t c = static_cast<uint8_t>(input[pos]);
      const bool eq =
          (cflags & REG_ICASE)
              ? (internal::tolower(static_cast<char>(c)) ==
                 internal::tolower(static_cast<char>(n.ch)))
              : (c == n.ch);
      return eq ? static_cast<uint16_t>(1u << (pos + 1)) : 0;
    }
    case Kind::Dot:
      if (pos >= len)
        return 0;
      if ((cflags & REG_NEWLINE) && input[pos] == '\n')
        return 0;
      return static_cast<uint16_t>(1u << (pos + 1));
    case Kind::CharSet: {
      if (pos >= len)
        return 0;
      const uint8_t c = static_cast<uint8_t>(input[pos]);
      const bool neg = (n.set_mask & 0x80u) != 0;
      if (neg && (cflags & REG_NEWLINE) && c == '\n')
        return 0;
      const bool in = (char_bit(c, (cflags & REG_ICASE) != 0) &
                       (n.set_mask & 0x7Fu)) != 0;
      return (neg ? !in : in) ? static_cast<uint16_t>(1u << (pos + 1)) : 0;
    }
    case Kind::AnchorBol: {
      const bool ok =
          (pos == 0 && !(eflags & REG_NOTBOL)) ||
          (pos > 0 && (cflags & REG_NEWLINE) && input[pos - 1] == '\n');
      return ok ? static_cast<uint16_t>(1u << pos) : 0;
    }
    case Kind::AnchorEol: {
      const bool ok =
          (pos == len && !(eflags & REG_NOTEOL)) ||
          (pos < len && (cflags & REG_NEWLINE) && input[pos] == '\n');
      return ok ? static_cast<uint16_t>(1u << pos) : 0;
    }
    case Kind::AnchorWb:
    case Kind::AnchorNwb: {
      const bool wp = pos > 0 && is_word(static_cast<uint8_t>(input[pos - 1]));
      const bool wc = pos < len && is_word(static_cast<uint8_t>(input[pos]));
      const bool ok = (n.kind == Kind::AnchorWb) ? (wp != wc) : (wp == wc);
      return ok ? static_cast<uint16_t>(1u << pos) : 0;
    }
    case Kind::Alt:
      return static_cast<uint16_t>(reach(n.a, pos, input, eflags) |
                                   reach(n.b, pos, input, eflags));
    case Kind::Concat: {
      const uint16_t mid = reach(n.a, pos, input, eflags);
      uint16_t out = 0;
      for (size_t p = pos; p <= len; ++p) {
        if ((mid & (1u << p)) != 0)
          out |= reach(n.b, p, input, eflags);
      }
      return out;
    }
    case Kind::Repeat: {
      uint16_t cur = static_cast<uint16_t>(1u << pos);
      uint16_t out = (n.min_rep == 0) ? cur : 0;
      const size_t lim = (n.max_rep == 255) ? (MAX_LEN + 2) : n.max_rep;
      for (size_t k = 1; k <= lim; ++k) {
        uint16_t next = 0;
        for (size_t p = pos; p <= len; ++p) {
          if ((cur & (1u << p)) != 0)
            next |= reach(n.a, p, input, eflags);
        }
        cur = next;
        if (k >= n.min_rep) {
          const uint16_t prev_out = out;
          out |= cur;
          if (n.max_rep == 255 && out == prev_out && k > n.min_rep + 1)
            break;
        }
        if (cur == 0)
          break;
      }
      return out;
    }
    }
    return 0;
  }

public:
  bool compile(cpp::string_view pattern, int flags) {
    count = 0;
    cflags = flags;
    cpp::string_view rem = pattern;
    valid = parse_alt(rem, root) && rem.empty();
    return valid;
  }

  RefSpan match_span(cpp::string_view input, int eflags = 0) const {
    if (!valid || input.size() > MAX_LEN)
      return {};
    for (size_t s = 0; s <= input.size(); ++s) {
      const uint16_t ends = reach(root, s, input, eflags);
      if (ends != 0) {
        size_t best_e = s;
        for (size_t e = s; e <= input.size(); ++e) {
          if ((ends & (1u << e)) != 0)
            best_e = e;
        }
        return {true, s, best_e};
      }
    }
    return {false, 0, 0};
  }
};

} // namespace testing
} // namespace regex
} // namespace LIBC_NAMESPACE_DECL

#endif // LLVM_LIBC_TEST_SRC___SUPPORT_REGEX_REFERENCE_MATCHER_H
