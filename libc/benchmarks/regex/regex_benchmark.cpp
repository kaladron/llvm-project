//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Throughput and latency microbenchmarks for LLVM libc POSIX regex.
///
//===----------------------------------------------------------------------===//

#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>

#include "hdr/regex_macros.h"
#include "hdr/types/regex_t.h"
#include "hdr/types/regmatch_t.h"
#include "src/regex/regcomp.h"
#include "src/regex/regexec.h"
#include "src/regex/regfree.h"

namespace {

using Clock = std::chrono::steady_clock;

void bench_match(const char *label, const char *pattern, int cflags,
                 const std::string &haystack, size_t nmatch, int iters) {
  regex_t preg{};
  auto t0 = Clock::now();
  int rc = LIBC_NAMESPACE::regcomp(&preg, pattern, cflags);
  auto t1 = Clock::now();
  if (rc != 0) {
    std::printf("%-32s regcomp FAILED (%d)\n", label, rc);
    return;
  }
  double compile_us =
      std::chrono::duration<double, std::micro>(t1 - t0).count();

  regmatch_t pm[4]{};
  // Cold run.
  auto tc0 = Clock::now();
  int cold_rc = LIBC_NAMESPACE::regexec(&preg, haystack.c_str(), nmatch, pm, 0);
  auto tc1 = Clock::now();
  double cold_ns_per_byte =
      std::chrono::duration<double, std::nano>(tc1 - tc0).count() /
      static_cast<double>(haystack.size() ? haystack.size() : 1);

  // Warm runs.
  auto tw0 = Clock::now();
  volatile int sink = 0;
  for (int i = 0; i < iters; ++i)
    sink = LIBC_NAMESPACE::regexec(&preg, haystack.c_str(), nmatch, pm, 0);
  auto tw1 = Clock::now();
  double total_ns =
      std::chrono::duration<double, std::nano>(tw1 - tw0).count();
  double warm_ns_per_byte =
      total_ns / (static_cast<double>(iters) *
                  static_cast<double>(haystack.size() ? haystack.size() : 1));
  double gbps = (warm_ns_per_byte > 0.0) ? (1.0 / warm_ns_per_byte) : 0.0;

  std::printf(
      "%-32s rc=%d compile=%7.1f us  cold=%6.2f ns/B  warm=%6.3f ns/B "
      "(%5.2f GB/s)\n",
      label, cold_rc, compile_us, cold_ns_per_byte, warm_ns_per_byte, gbps);
  LIBC_NAMESPACE::regfree(&preg);
  (void)sink;
}

} // namespace

int main() {
  std::string hay64k(65536, 'x');
  hay64k.replace(65000, 12, "needle_12345");
  bench_match("literal_64k_nosub", "needle_12345", REG_EXTENDED | REG_NOSUB,
              hay64k, 0, 5000);
  bench_match("literal_64k_span", "needle_12345", REG_EXTENDED, hay64k, 1,
              5000);

  std::string loop64k(65536, 'a');
  loop64k.replace(100, 4, "foo:");
  loop64k.replace(65000, 4, ":bar");
  bench_match("interior_loop_64k_nosub", "foo:[^:]*:bar",
              REG_EXTENDED | REG_NOSUB, loop64k, 0, 2000);
  bench_match("interior_loop_64k_span", "foo:[^:]*:bar", REG_EXTENDED, loop64k,
              1, 2000);

  std::string anchored64k(65536, 'a');
  anchored64k.replace(0, 4, "foo:");
  anchored64k.replace(65000, 4, ":bar");
  bench_match("anchored_loop_64k_nosub", "^foo:[^:]*:bar",
              REG_EXTENDED | REG_NOSUB, anchored64k, 0, 5000);
  bench_match("anchored_loop_64k_span", "^foo:[^:]*:bar", REG_EXTENDED,
              anchored64k, 1, 5000);

  std::string dotc64k(65536, 'b');
  dotc64k[100] = 'a';
  dotc64k[65000] = 'c';
  bench_match("interior_a_dot_c_64k_nosub", "a.*c", REG_EXTENDED | REG_NOSUB,
              dotc64k, 0, 5000);
  bench_match("interior_a_dot_c_64k_span", "a.*c", REG_EXTENDED, dotc64k, 1,
              5000);

  std::string dfa64k(65536, ' ');
  for (size_t i = 0; i < 65000; i += 8)
    dfa64k.replace(i, 7, "abc_xyz");
  dfa64k.replace(65100, 9, "alpha:987");
  bench_match("warm_dfa_64k_nosub", "[a-z]+:[0-9]+", REG_EXTENDED | REG_NOSUB,
              dfa64k, 0, 1000);
  bench_match("warm_dfa_64k_span", "[a-z]+:[0-9]+", REG_EXTENDED, dfa64k, 1,
              1000);

  std::string patho10k(10000, 'x');
  for (size_t i = 200; i < patho10k.size(); i += 2)
    patho10k[i] = 'a';
  bench_match("bitvec_nfa_a_dot_100", "a.{100}", REG_EXTENDED, patho10k, 1,
              100);
  return 0;
}
