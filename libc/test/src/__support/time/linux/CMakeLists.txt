add_libc_test(
  timeout_test
  SUITE libc-support-time-tests
  SRCS timeout_test.cpp
  DEPENDS
    libc.hdr.stdint_proxy
    libc.hdr.time_macros
    libc.hdr.types.clockid_t
    libc.hdr.types.struct_timespec
    libc.hdr.types.time_t
    libc.src.__support.time.abs_timeout
    libc.src.__support.time.clock_conversion
    libc.src.__support.time.clock_conversion_math
    libc.src.__support.time.clock_gettime
    libc.src.__support.time.monotonicity
    libc.src.__support.time.units
    libc.src.__support.CPP.expected
    libc.src.__support.CPP.limits
)
