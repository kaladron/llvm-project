//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Unittests for toupper_l.
///
//===----------------------------------------------------------------------===//

#include "hdr/locale_macros.h"
#include "src/__support/CPP/scope.h"
#include "src/__support/CPP/span.h"
#include "src/ctype/toupper_l.h"
#include "src/locale/freelocale.h"
#include "src/locale/newlocale.h"

#include "test/UnitTest/Test.h"

namespace {

constexpr char UPPER_ARR[] = {
    'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 'I', 'J', 'K', 'L', 'M',
    'N', 'O', 'P', 'Q', 'R', 'S', 'T', 'U', 'V', 'W', 'X', 'Y', 'Z',
};
constexpr char LOWER_ARR[] = {
    'a', 'b', 'c', 'd', 'e', 'f', 'g', 'h', 'i', 'j', 'k', 'l', 'm',
    'n', 'o', 'p', 'q', 'r', 's', 't', 'u', 'v', 'w', 'x', 'y', 'z',
};

static_assert(
    sizeof(UPPER_ARR) == sizeof(LOWER_ARR),
    "There must be the same number of uppercase and lowercase letters.");

constexpr int span_index(int ch, LIBC_NAMESPACE::cpp::span<const char> arr) {
  for (size_t i = 0; i < arr.size(); ++i)
    if (static_cast<int>(static_cast<unsigned char>(arr[i])) == ch)
      return static_cast<int>(i);
  return -1;
}

} // namespace

TEST(LlvmLibcToUpperL, DefaultLocale) {
  locale_t locale = LIBC_NAMESPACE::newlocale(LC_ALL_MASK, "C", nullptr);
  ASSERT_NE(locale, nullptr);
  LIBC_NAMESPACE::cpp::scope_exit free_locale(
      [&] { LIBC_NAMESPACE::freelocale(locale); });

  for (int ch = -255; ch <= 256; ++ch) {
    int char_index = span_index(ch, LOWER_ARR);
    if (char_index != -1)
      EXPECT_EQ(
          LIBC_NAMESPACE::toupper_l(ch, locale),
          static_cast<int>(static_cast<unsigned char>(UPPER_ARR[char_index])));
    else
      EXPECT_EQ(LIBC_NAMESPACE::toupper_l(ch, locale), ch);
  }
}
