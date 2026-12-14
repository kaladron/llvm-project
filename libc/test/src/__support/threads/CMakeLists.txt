add_libc_testsuite(libc-support-threads-tests PARENT libc-support-tests)

if(TARGET libc.src.__support.threads.${LIBC_TARGET_OS}.futex_utils)
  add_libc_test(
    futex_utils_test
    SUITE
      libc-support-threads-tests
    SRCS
      futex_utils_test.cpp
    DEPENDS
      libc.src.__support.threads.futex_utils
  )
endif()

if(TARGET libc.src.__support.threads.${LIBC_TARGET_OS}.callonce)
  add_libc_test(
    callonce_test
    SUITE
      libc-support-threads-tests
    SRCS
      callonce_test.cpp
    DEPENDS
      libc.src.__support.CPP.atomic
      libc.src.__support.threads.callonce
  )
endif()

if(LIBC_TARGET_OS_IS_LINUX AND TARGET libc.src.__support.threads.identifier)
  set(identifier_test_extra_deps "")
  if(LLVM_LIBC_FULL_BUILD)
    list(APPEND identifier_test_extra_deps
      libc.hdr.stdint_proxy
      libc.src.__support.CPP.scope
      libc.src.__support.threads.single_threaded
    )
  endif()
  if(TARGET libc.src.__support.OSUtil.linux.syscall_wrappers.gettid)
    list(APPEND identifier_test_extra_deps
      libc.src.__support.OSUtil.linux.syscall_wrappers.gettid
    )
  endif()
  add_libc_test(
    identifier_test
    SUITE
      libc-support-threads-tests
    SRCS
      identifier_test.cpp
    DEPENDS
      libc.hdr.types.pid_t
      libc.src.__support.macros.properties.os
      libc.src.__support.threads.identifier
      ${identifier_test_extra_deps}
  )
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/${LIBC_TARGET_OS})
  add_subdirectory(${LIBC_TARGET_OS})
endif()
