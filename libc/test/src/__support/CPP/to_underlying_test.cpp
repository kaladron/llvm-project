//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Unit tests for cpp::to_underlying.
///
//===----------------------------------------------------------------------===//

#include "hdr/stdint_proxy.h"
#include "src/__support/CPP/type_traits.h"
#include "src/__support/CPP/utility.h"
#include "test/UnitTest/Test.h"

namespace {

using LIBC_NAMESPACE::cpp::declval;
using LIBC_NAMESPACE::cpp::false_type;
using LIBC_NAMESPACE::cpp::is_integral_v;
using LIBC_NAMESPACE::cpp::is_same_v;
using LIBC_NAMESPACE::cpp::to_underlying;
using LIBC_NAMESPACE::cpp::true_type;
using LIBC_NAMESPACE::cpp::underlying_type_t;
using LIBC_NAMESPACE::cpp::void_t;

enum UnscopedDefault {
  DefaultVal = 3,
};

enum UnscopedU8 : uint8_t {
  UnscopedZero = 0,
  UnscopedMax = 255,
};

enum class ScopedDefault {
  Neg = -7,
  Pos = 42,
};

enum class ScopedBool : bool {
  Off = false,
  On = true,
};

enum class ScopedU8 : uint8_t {
  A = 0,
  B = 5,
  C = 200,
};

enum class ScopedI8 : int8_t {
  Min = -128,
  Max = 127,
};

enum class ScopedU32 : uint32_t {
  Mask = 0xdeadbeefU,
};

enum class ScopedI64 : int64_t {
  Neg = -0x123456789abcLL,
};

enum class ScopedU64 : uint64_t {
  High = 0xfedcba9876543210ULL,
};

enum class OpaqueU16 : uint16_t;

template <typename T, typename = void> struct has_to_underlying : false_type {};

template <typename T>
struct has_to_underlying<T, void_t<decltype(to_underlying(declval<T>()))>>
    : true_type {};

struct NonEnum {};
struct Incomplete;

struct ConvertibleToEnum {
  operator ScopedU8() const;
};

} // namespace

TEST(LlvmLibcToUnderlyingTest, ScopedAndUnscopedEnums) {
  static_assert(is_integral_v<decltype(to_underlying(DefaultVal))>);
  static_assert(is_same_v<decltype(to_underlying(DefaultVal)),
                          underlying_type_t<UnscopedDefault>>);
  static_assert(is_same_v<decltype(to_underlying(UnscopedMax)), uint8_t>);
  static_assert(is_same_v<decltype(to_underlying(ScopedDefault::Pos)), int>);
  static_assert(is_same_v<decltype(to_underlying(ScopedBool::On)), bool>);
  static_assert(is_same_v<decltype(to_underlying(ScopedU8::C)), uint8_t>);
  static_assert(
      is_same_v<decltype(to_underlying<const ScopedU8>(ScopedU8::B)), uint8_t>);
  static_assert(is_same_v<decltype(to_underlying(ScopedI8::Min)), int8_t>);
  static_assert(is_same_v<decltype(to_underlying(ScopedU32::Mask)), uint32_t>);
  static_assert(is_same_v<decltype(to_underlying(ScopedI64::Neg)), int64_t>);
  static_assert(is_same_v<decltype(to_underlying(ScopedU64::High)), uint64_t>);
  static_assert(
      is_same_v<decltype(to_underlying(declval<OpaqueU16>())), uint16_t>);

  static_assert(noexcept(to_underlying(ScopedU8::B)));
  static_assert(to_underlying(DefaultVal) == 3);
  static_assert(to_underlying(ScopedBool::On) == true);
  static_assert(to_underlying(ScopedU8::B) == uint8_t{5});
  static_assert(to_underlying(ScopedDefault::Neg) == -7);
  static_assert(to_underlying(ScopedU32::Mask) == 0xdeadbeefU);
  static_assert(to_underlying(static_cast<OpaqueU16>(0xbeefU)) ==
                uint16_t{0xbeefU});

  ScopedU8 lval = ScopedU8::B;
  const ScopedU8 clval = ScopedU8::C;
  volatile ScopedU8 vlval = ScopedU8::A;
  EXPECT_EQ(to_underlying(lval), uint8_t{5});
  EXPECT_EQ(to_underlying(clval), uint8_t{200});
  EXPECT_EQ(to_underlying(vlval), uint8_t{0});

  EXPECT_EQ(to_underlying(DefaultVal),
            static_cast<underlying_type_t<UnscopedDefault>>(3));
  EXPECT_EQ(to_underlying(UnscopedZero), uint8_t{0});
  EXPECT_EQ(to_underlying(UnscopedMax), uint8_t{255});
  EXPECT_EQ(to_underlying(ScopedDefault::Neg), -7);
  EXPECT_EQ(to_underlying(ScopedDefault::Pos), 42);
  EXPECT_EQ(to_underlying(ScopedBool::Off), false);
  EXPECT_EQ(to_underlying(ScopedBool::On), true);
  EXPECT_EQ(to_underlying(ScopedU8::A), uint8_t{0});
  EXPECT_EQ(to_underlying(ScopedU8::C), uint8_t{200});
  EXPECT_EQ(to_underlying(ScopedI8::Min), int8_t{-128});
  EXPECT_EQ(to_underlying(ScopedI8::Max), int8_t{127});
  EXPECT_EQ(to_underlying(ScopedU32::Mask), uint32_t{0xdeadbeefU});
  EXPECT_EQ(to_underlying(ScopedI64::Neg), int64_t{-0x123456789abcLL});
  EXPECT_EQ(to_underlying(ScopedU64::High), uint64_t{0xfedcba9876543210ULL});
  EXPECT_EQ(to_underlying(static_cast<OpaqueU16>(0xbeefU)), uint16_t{0xbeefU});
}

TEST(LlvmLibcToUnderlyingTest, RejectsNonEnumsViaSfinae) {
  static_assert(has_to_underlying<UnscopedDefault>::value);
  static_assert(has_to_underlying<UnscopedU8>::value);
  static_assert(has_to_underlying<ScopedU8>::value);
  static_assert(has_to_underlying<OpaqueU16>::value);
  static_assert(has_to_underlying<ScopedU8 &>::value);
  static_assert(has_to_underlying<const ScopedU8>::value);
  static_assert(has_to_underlying<const ScopedU8 &>::value);
  static_assert(has_to_underlying<volatile ScopedU8>::value);
  static_assert(has_to_underlying<volatile ScopedU8 &>::value);
  static_assert(!has_to_underlying<int>::value);
  static_assert(!has_to_underlying<uint8_t>::value);
  static_assert(!has_to_underlying<bool>::value);
  static_assert(!has_to_underlying<NonEnum>::value);
  static_assert(!has_to_underlying<ConvertibleToEnum>::value);
  static_assert(!has_to_underlying<Incomplete *>::value);
  static_assert(!has_to_underlying<ScopedU8 *>::value);
  static_assert(!has_to_underlying<void()>::value);
  static_assert(!has_to_underlying<void (*)()>::value);
}
