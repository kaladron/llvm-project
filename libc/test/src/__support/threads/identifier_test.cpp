//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Unittests for thread identifier helpers.
///
//===----------------------------------------------------------------------===//

#include "hdr/types/pid_t.h"
#include "src/__support/OSUtil/linux/syscall_wrappers/gettid.h"
#include "src/__support/threads/identifier.h"
#include "test/UnitTest/Test.h"

#ifdef LIBC_FULL_BUILD
#include "src/__support/CPP/atomic.h"
#include "src/__support/threads/tcb.h"

namespace {

class ScopedLibcTcbState {
  bool prev;

public:
  explicit ScopedLibcTcbState(bool initialized)
      : prev(LIBC_NAMESPACE::internal::libc_tcb_initialized.exchange(
            initialized, LIBC_NAMESPACE::cpp::MemoryOrder::RELAXED)) {}
  ~ScopedLibcTcbState() {
    LIBC_NAMESPACE::internal::libc_tcb_initialized.store(
        prev, LIBC_NAMESPACE::cpp::MemoryOrder::RELAXED);
  }
  ScopedLibcTcbState(const ScopedLibcTcbState &) = delete;
  ScopedLibcTcbState &operator=(const ScopedLibcTcbState &) = delete;
};

} // namespace
#endif

TEST(LlvmLibcSupportThreadsIdentifierTest, GetTidAndCacheBehavior) {
  pid_t tid = LIBC_NAMESPACE::internal::gettid();
  EXPECT_GT(tid, static_cast<pid_t>(0));
  EXPECT_EQ(tid, LIBC_NAMESPACE::linux_syscalls::gettid());

#ifdef LIBC_FULL_BUILD
  if (LIBC_NAMESPACE::has_libc_tcb()) {
    pid_t *cache = LIBC_NAMESPACE::internal::get_tid_cache();
    ASSERT_NE(cache, nullptr);
    EXPECT_EQ(*cache, tid);

    // Exercise the cache-miss slow path and restore the cached TID.
    LIBC_NAMESPACE::internal::force_set_tid(0);
    EXPECT_EQ(*cache, static_cast<pid_t>(0));
    EXPECT_EQ(LIBC_NAMESPACE::internal::gettid(), tid);
    LIBC_NAMESPACE::internal::force_set_tid(tid);
    EXPECT_EQ(*cache, tid);
    EXPECT_EQ(LIBC_NAMESPACE::internal::gettid(), tid);

    // Exercise the no-TCB fallback path (e.g. non-hermetic host unit tests).
    ScopedLibcTcbState disable_tcb(false);
    EXPECT_FALSE(LIBC_NAMESPACE::has_libc_tcb());
    EXPECT_EQ(LIBC_NAMESPACE::internal::get_tid_cache(), nullptr);
    EXPECT_EQ(LIBC_NAMESPACE::internal::gettid(), tid);
    LIBC_NAMESPACE::internal::force_set_tid(0);
    EXPECT_EQ(LIBC_NAMESPACE::internal::gettid(), tid);
  } else {
    EXPECT_EQ(LIBC_NAMESPACE::internal::get_tid_cache(), nullptr);
    LIBC_NAMESPACE::internal::force_set_tid(0);
    EXPECT_EQ(LIBC_NAMESPACE::internal::gettid(), tid);
  }
#else
  EXPECT_EQ(LIBC_NAMESPACE::internal::get_tid_cache(), nullptr);
  LIBC_NAMESPACE::internal::force_set_tid(0);
  EXPECT_EQ(LIBC_NAMESPACE::internal::gettid(), tid);
#endif
}
