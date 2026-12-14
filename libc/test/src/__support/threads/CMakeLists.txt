add_libc_testsuite(libc-support-threads-tests PARENT libc-support-tests)

if(TARGET libc.src.__support.threads.${LIBC_TARGET_OS}.futex_utils)
  set(futex_utils_test_deps
    libc.hdr.errno_macros
    libc.src.__support.CPP.optional
    libc.src.__support.threads.futex_utils
  )
  if(LIBC_TARGET_OS STREQUAL "linux")
    list(APPEND futex_utils_test_deps
      libc.hdr.stdint_proxy
      libc.hdr.types.struct_timespec
      libc.src.__support.CPP.atomic
      libc.src.__support.error_or
      libc.src.__support.threads.futex_wait_outcome
      libc.src.__support.time.abs_timeout
    )
  endif()
  add_libc_test(
    futex_utils_test
    SUITE
      libc-support-threads-tests
    SRCS
      futex_utils_test.cpp
    DEPENDS
      ${futex_utils_test_deps}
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

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/${LIBC_TARGET_OS})
  add_subdirectory(${LIBC_TARGET_OS})
endif()
