//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Deterministic differential tests comparing POSIX regcomp/regexec against an
/// independent bitmask-reachability reference oracle.
///
//===----------------------------------------------------------------------===//

#include "src/regex/regcomp.h"
#include "src/regex/regexec.h"
#include "src/regex/regfree.h"
#include "test/UnitTest/Test.h"
#include "test/src/__support/regex/reference_matcher.h"

#include "hdr/regex_macros.h"
#include "hdr/stdint_proxy.h"
#include "hdr/types/regex_t.h"
#include "hdr/types/regmatch_t.h"
#include "hdr/types/regoff_t.h"
#include "hdr/types/size_t.h"
#include "src/__support/CPP/scope.h"
#include "src/__support/CPP/string_view.h"

using LIBC_NAMESPACE::cpp::scope_exit;
using LIBC_NAMESPACE::cpp::string_view;
using LIBC_NAMESPACE::regex::testing::ReferenceMatcher;
using LIBC_NAMESPACE::regex::testing::RefSpan;

namespace {

struct XorShift64 {
  uint64_t state = 0x9E3779B97F4A7C15ULL;

  uint32_t next() {
    uint64_t x = state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    state = x;
    return static_cast<uint32_t>(x);
  }
};

void append_char(char *buf, size_t &pos, size_t cap, char c) {
  if (pos + 1 < cap) {
    buf[pos] = c;
    ++pos;
  }
}

void gen_ere(XorShift64 &rng, char *buf, size_t &pos, size_t cap, int depth) {
  if (pos + 8 >= cap)
    return;
  const uint32_t kind = rng.next() % (depth < 2 ? 7u : 4u);
  bool repeatable = true;
  switch (kind) {
  case 0:
    append_char(buf, pos, cap, "abc.\n"[rng.next() % 5]);
    break;
  case 1: {
    append_char(buf, pos, cap, '[');
    if (rng.next() % 2)
      append_char(buf, pos, cap, '^');
    append_char(buf, pos, cap, "abc"[rng.next() % 3]);
    if (rng.next() % 2)
      append_char(buf, pos, cap, "bc "[rng.next() % 3]);
    append_char(buf, pos, cap, ']');
    break;
  }
  case 2: {
    const uint32_t a = rng.next() % 4;
    if (a == 0) {
      append_char(buf, pos, cap, '^');
    } else if (a == 1) {
      append_char(buf, pos, cap, '$');
    } else {
      append_char(buf, pos, cap, '\\');
      append_char(buf, pos, cap, a == 2 ? 'b' : 'B');
    }
    repeatable = false;
    break;
  }
  case 3:
    append_char(buf, pos, cap, "ab"[rng.next() % 2]);
    break;
  case 4:
    append_char(buf, pos, cap, '(');
    gen_ere(rng, buf, pos, cap, depth + 1);
    append_char(buf, pos, cap, '|');
    gen_ere(rng, buf, pos, cap, depth + 1);
    append_char(buf, pos, cap, ')');
    break;
  case 5:
    append_char(buf, pos, cap, '(');
    gen_ere(rng, buf, pos, cap, depth + 1);
    append_char(buf, pos, cap, ')');
    break;
  default:
    gen_ere(rng, buf, pos, cap, depth + 1);
    gen_ere(rng, buf, pos, cap, depth + 1);
    return;
  }
  if (!repeatable || pos + 6 >= cap)
    return;
  const uint32_t q = rng.next() % 6;
  if (q == 0) {
    append_char(buf, pos, cap, '*');
  } else if (q == 1) {
    append_char(buf, pos, cap, '+');
  } else if (q == 2) {
    append_char(buf, pos, cap, '?');
  } else if (q == 3) {
    const uint32_t lo = rng.next() % 3;
    const uint32_t hi = lo + (rng.next() % 2);
    append_char(buf, pos, cap, '{');
    append_char(buf, pos, cap, static_cast<char>('0' + lo));
    append_char(buf, pos, cap, ',');
    append_char(buf, pos, cap, static_cast<char>('0' + hi));
    append_char(buf, pos, cap, '}');
  }
}

void ere_to_gnu_bre(string_view ere, char *out, size_t cap) {
  size_t pos = 0;
  bool in_bracket = false;
  for (size_t i = 0; i < ere.size(); ++i) {
    const char c = ere[i];
    if (in_bracket) {
      if (c == ']')
        in_bracket = false;
      append_char(out, pos, cap, c);
      continue;
    }
    if (c == '[') {
      in_bracket = true;
      append_char(out, pos, cap, c);
      continue;
    }
    if (c == '\\' && i + 1 < ere.size()) {
      append_char(out, pos, cap, c);
      ++i;
      append_char(out, pos, cap, ere[i]);
      continue;
    }
    if (c == '(' || c == ')' || c == '{' || c == '}' || c == '|' || c == '+' ||
        c == '?')
      append_char(out, pos, cap, '\\');
    append_char(out, pos, cap, c);
  }
  out[pos] = '\0';
}

} // namespace

TEST(LlvmLibcRegexDifferentialTest, RandomEreMatchesReferenceOracle) {
  XorShift64 rng;
  const int flag_sets[] = {REG_EXTENDED, REG_EXTENDED | REG_ICASE,
                           REG_EXTENDED | REG_NEWLINE};

  // Keep pattern count bounded so total bump-allocated memory stays well below
  // the 1 MiB freestanding hermetic test heap limit.
  for (size_t p = 0; p < 180; ++p) {
    char pat[64];
    size_t plen = 0;
    gen_ere(rng, pat, plen, sizeof(pat), 0);
    pat[plen] = '\0';
    const int cflags = flag_sets[p % 3];

    ReferenceMatcher ref;
    ASSERT_TRUE(ref.compile(string_view(pat, plen), cflags))
        << "pattern " << pat << "\n";

    regex_t preg{};
    ASSERT_EQ(LIBC_NAMESPACE::regcomp(&preg, pat, cflags), 0)
        << "pattern " << pat << "\n";
    scope_exit free_guard([&preg] { LIBC_NAMESPACE::regfree(&preg); });

    for (size_t s = 0; s < 6; ++s) {
      char in[10];
      const size_t ilen = rng.next() % 8;
      for (size_t j = 0; j < ilen; ++j)
        in[j] = "abc \nA"[rng.next() % 6];
      in[ilen] = '\0';

      const int eflags = (s == 5) ? (REG_NOTBOL | REG_NOTEOL) : 0;
      const RefSpan want = ref.match_span(string_view(in, ilen), eflags);

      const size_t nmatch = (p % 10 == 0) ? 5 : 1;
      regmatch_t pm[5];
      for (size_t g = 0; g < 5; ++g)
        pm[g] = {-7, -7};
      const int rc = LIBC_NAMESPACE::regexec(&preg, in, nmatch, pm, eflags);
      const int rc0 = LIBC_NAMESPACE::regexec(&preg, in, 0, nullptr, eflags);
      EXPECT_EQ(rc, rc0);

      if (want.matched) {
        ASSERT_EQ(rc, 0) << "pat=" << pat << " in=" << in << "\n";
        EXPECT_EQ(pm[0].rm_so, static_cast<regoff_t>(want.start))
            << "pat=" << pat << "\n";
        EXPECT_EQ(pm[0].rm_eo, static_cast<regoff_t>(want.end))
            << "pat=" << pat << "\n";
        for (size_t g = 1; g < nmatch; ++g) {
          if (pm[g].rm_so != -1 || pm[g].rm_eo != -1) {
            EXPECT_GE(pm[g].rm_so, pm[0].rm_so);
            EXPECT_LE(pm[g].rm_so, pm[g].rm_eo);
            EXPECT_LE(pm[g].rm_eo, pm[0].rm_eo);
          }
        }
      } else {
        EXPECT_EQ(rc, REG_NOMATCH) << "pat=" << pat << " in=" << in << "\n";
      }
    }
  }
}

TEST(LlvmLibcRegexDifferentialTest, RandomBreMatchesReferenceOracle) {
  XorShift64 rng{0x123456789ABCDEF1ULL};
  for (size_t p = 0; p < 60; ++p) {
    char ere[48];
    size_t elen = 0;
    // Generate anchor-free ERE patterns so BRE context-dependent ^/$ rules
    // match ERE semantics 1-to-1 when converted via ere_to_gnu_bre.
    append_char(ere, elen, sizeof(ere), '(');
    append_char(ere, elen, sizeof(ere), "abc."[rng.next() % 4]);
    append_char(ere, elen, sizeof(ere), '|');
    append_char(ere, elen, sizeof(ere), "abc"[rng.next() % 3]);
    append_char(ere, elen, sizeof(ere), "abc"[rng.next() % 3]);
    append_char(ere, elen, sizeof(ere), ')');
    const char qs[] = {'*', '+', '?'};
    append_char(ere, elen, sizeof(ere), qs[rng.next() % 3]);
    append_char(ere, elen, sizeof(ere), "abc"[rng.next() % 3]);
    ere[elen] = '\0';

    char bre[96];
    ere_to_gnu_bre(string_view(ere, elen), bre, sizeof(bre));

    ReferenceMatcher ref;
    ASSERT_TRUE(ref.compile(string_view(ere, elen), REG_EXTENDED));

    regex_t preg{};
    ASSERT_EQ(LIBC_NAMESPACE::regcomp(&preg, bre, 0), 0) << "bre=" << bre;
    scope_exit free_guard([&preg] { LIBC_NAMESPACE::regfree(&preg); });

    for (size_t s = 0; s < 5; ++s) {
      char in[10];
      const size_t ilen = rng.next() % 8;
      for (size_t j = 0; j < ilen; ++j)
        in[j] = "abc"[rng.next() % 3];
      in[ilen] = '\0';

      const RefSpan want = ref.match_span(string_view(in, ilen), 0);
      regmatch_t pm[1] = {};
      const int rc = LIBC_NAMESPACE::regexec(&preg, in, 1, pm, 0);
      if (want.matched) {
        ASSERT_EQ(rc, 0) << "bre=" << bre;
        EXPECT_EQ(pm[0].rm_so, static_cast<regoff_t>(want.start));
        EXPECT_EQ(pm[0].rm_eo, static_cast<regoff_t>(want.end));
      } else {
        EXPECT_EQ(rc, REG_NOMATCH) << "bre=" << bre;
      }
    }
  }
}
