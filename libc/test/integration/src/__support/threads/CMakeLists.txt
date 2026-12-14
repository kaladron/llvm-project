if(NOT (TARGET libc.src.__support.threads.thread AND
    TARGET libc.src.__support.threads.mutex))
  return()
endif()

add_libc_testsuite(libc-support-threads-integration-tests PARENT libc-integration-tests)

if(TARGET libc.src.__support.threads.futex_utils)
  add_header_library(
    thread_test_support
    HDRS
      thread_test_support.h
    DEPENDS
      libc.hdr.types.size_t
      libc.src.__support.CPP.atomic
      libc.src.__support.CPP.utility
      libc.src.__support.macros.attributes
      libc.src.__support.macros.config
      libc.src.__support.threads.futex_utils
      libc.src.__support.threads.sleep
      libc.src.__support.threads.thread
  )
endif()

if(TARGET libc.src.__support.threads.callonce AND
    TARGET libc.test.integration.src.__support.threads.thread_test_support)
  add_integration_test(
    callonce_spurious_wake_test
    SUITE
      libc-support-threads-integration-tests
    SRCS
      callonce_spurious_wake_test.cpp
    DEPENDS
      .thread_test_support
      libc.src.__support.threads.callonce
  )

  add_integration_test(
    callonce_publication_test
    SUITE
      libc-support-threads-integration-tests
    SRCS
      callonce_publication_test.cpp
    DEPENDS
      .thread_test_support
      libc.src.__support.CPP.atomic
      libc.src.__support.threads.callonce
  )
endif()

add_integration_test(
  thread_detach_test
  SUITE
    libc-support-threads-integration-tests
  SRCS
    thread_detach_test.cpp
  DEPENDS
    libc.src.__support.threads.mutex
    libc.src.__support.threads.thread
)

add_integration_test(
  thread_tls_test
  SUITE
    libc-support-threads-integration-tests
  SRCS
    thread_tls_test.cpp
  DEPENDS
    libc.src.__support.threads.thread
)

add_integration_test(
  main_exit_test
  SUITE
    libc-support-threads-integration-tests
  SRCS
    main_exit_test.cpp
  DEPENDS
    libc.src.stdlib.__cxa_thread_atexit_impl
)

add_integration_test(
  double_exit_test
  SUITE
    libc-support-threads-integration-tests
  SRCS
    double_exit_test.cpp
  DEPENDS
    libc.src.stdlib.exit
    libc.src.stdlib.__cxa_thread_atexit_impl
)

add_integration_test(
  futex_requeue_test
  SUITE
    libc-support-threads-integration-tests
  SRCS
    futex_requeue_test.cpp
  DEPENDS
    libc.hdr.errno_macros
    libc.include.pthread
    libc.src.pthread.pthread_create
    libc.src.pthread.pthread_join
)

add_integration_test(
  cndvar_test
  SUITE
    libc-support-threads-integration-tests
  SRCS
    cndvar_test.cpp
  DEPENDS
    libc.hdr.time_macros
    libc.src.__support.CPP.expected
    libc.src.__support.threads.CndVar
    libc.src.__support.threads.mutex
    libc.src.__support.threads.mutex_common
    libc.src.__support.threads.sleep
    libc.src.__support.time.clock_gettime
    libc.src.threads.thrd_create
    libc.src.threads.thrd_join
)

add_integration_test(
  single_threaded_test
  SUITE
    libc-support-threads-integration-tests
  SRCS
    single_threaded_test.cpp
  DEPENDS
    libc.hdr.errno_macros
    libc.hdr.pthread_macros
    libc.hdr.sched_macros
    libc.hdr.signal_macros
    libc.hdr.stdint_proxy
    libc.hdr.sys_mman_macros
    libc.hdr.sys_wait_macros
    libc.hdr.types.pid_t
    libc.include.pthread
    libc.src.__support.CPP.atomic
    libc.src.__support.CPP.optional
    libc.src.__support.CPP.scope
    libc.src.__support.OSUtil.linux.syscall_wrappers.gettid
    libc.src.__support.OSUtil.osutil
    libc.src.__support.threads.identifier
    libc.src.__support.threads.raw_mutex
    libc.src.__support.threads.single_threaded
    libc.src.pthread.pthread_create
    libc.src.pthread.pthread_join
    libc.src.pthread.pthread_mutex_destroy
    libc.src.pthread.pthread_mutex_init
    libc.src.pthread.pthread_mutex_trylock
    libc.src.pthread.pthread_mutex_unlock
    libc.src.pthread.pthread_mutexattr_destroy
    libc.src.pthread.pthread_mutexattr_init
    libc.src.pthread.pthread_mutexattr_setpshared
    libc.src.sched.clone
    libc.src.sched.sched_yield
    libc.src.sys.mman.mmap
    libc.src.sys.mman.munmap
    libc.src.sys.wait.waitpid
    libc.src.unistd.fork
)
