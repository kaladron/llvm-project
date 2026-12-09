//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// libFuzzer target exercising regcomp, regexec, regerror, and regfree across
/// arbitrary flags, patterns, and inputs.
///
//===----------------------------------------------------------------------===//

#include "hdr/regex_macros.h"
#include "hdr/stdint_proxy.h"
#include "hdr/types/regex_t.h"
#include "hdr/types/regmatch_t.h"
#include "hdr/types/regoff_t.h"
#include "hdr/types/size_t.h"
#include "src/regex/regcomp.h"
#include "src/regex/regerror.h"
#include "src/regex/regexec.h"
#include "src/regex/regfree.h"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  if (size < 3)
    return 0;

  // Byte 0 encodes cflags/eflags, byte 1 encodes pattern length.
  const uint8_t flags_byte = data[0];
  int cflags = 0;
  if (flags_byte & (1u << 0))
    cflags |= REG_EXTENDED;
  if (flags_byte & (1u << 1))
    cflags |= REG_ICASE;
  if (flags_byte & (1u << 2))
    cflags |= REG_NOSUB;
  if (flags_byte & (1u << 3))
    cflags |= REG_NEWLINE;
  if (flags_byte & (1u << 4))
    cflags |= REG_NOSPEC;

  int eflags = 0;
  if (flags_byte & (1u << 5))
    eflags |= REG_NOTBOL;
  if (flags_byte & (1u << 6))
    eflags |= REG_NOTEOL;
  const bool use_startend = (flags_byte & (1u << 7)) != 0;

  const size_t payload_size = size - 2;
  const size_t pat_len = static_cast<size_t>(data[1]) % (payload_size + 1);
  const size_t in_len = payload_size - pat_len;

  // Copy pattern into a NUL-terminated buffer (stripping embedded NULs for
  // C-string regcomp).
  char *pat = new char[pat_len + 1];
  for (size_t i = 0; i < pat_len; ++i)
    pat[i] = data[2 + i] == 0 ? 'a' : static_cast<char>(data[2 + i]);
  pat[pat_len] = '\0';

  char *in = new char[in_len + 1];
  for (size_t i = 0; i < in_len; ++i)
    in[i] = static_cast<char>(data[2 + pat_len + i]);
  in[in_len] = '\0';

  regex_t preg{};
  const int crc = LIBC_NAMESPACE::regcomp(&preg, pat, cflags);
  if (crc != 0) {
    char errbuf[64];
    LIBC_NAMESPACE::regerror(crc, &preg, errbuf, sizeof(errbuf));
    LIBC_NAMESPACE::regfree(&preg);
    delete[] in;
    delete[] pat;
    return 0;
  }

  regmatch_t pm[10];
  for (size_t i = 0; i < 10; ++i)
    pm[i] = {-1, -1};

  int run_eflags = eflags;
  if (use_startend) {
    run_eflags |= REG_STARTEND;
    pm[0].rm_so = 0;
    pm[0].rm_eo = static_cast<regoff_t>(in_len);
  }

  const int erc = LIBC_NAMESPACE::regexec(&preg, in, 10, pm, run_eflags);
  if (erc == 0 && !(cflags & REG_NOSUB)) {
    const regoff_t limit = static_cast<regoff_t>(in_len);
    if (pm[0].rm_so < 0 || pm[0].rm_so > pm[0].rm_eo || pm[0].rm_eo > limit)
      __builtin_trap();
    for (size_t g = 1; g < 10; ++g) {
      if (pm[g].rm_so != -1 || pm[g].rm_eo != -1) {
        if (pm[g].rm_so < pm[0].rm_so || pm[g].rm_so > pm[g].rm_eo ||
            pm[g].rm_eo > pm[0].rm_eo)
          __builtin_trap();
      }
    }
  }

  LIBC_NAMESPACE::regfree(&preg);
  delete[] in;
  delete[] pat;
  return 0;
}
