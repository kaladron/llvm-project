if(NOT TARGET libc.src.__support.OSUtil.osutil)
  return()
endif()

add_header_library(
  futex_utils
  HDRS
    futex_utils.h
  DEPENDS
    libc.hdr.errno_macros
    libc.hdr.stdint_proxy
    libc.include.sys_syscall
    libc.src.__support.CPP.atomic
    libc.src.__support.CPP.limits
    libc.src.__support.CPP.optional
    libc.src.__support.OSUtil.osutil
    libc.src.__support.error_or
    libc.src.__support.macros.attributes
    libc.src.__support.macros.config
    libc.src.__support.macros.optimization
    libc.src.__support.threads.futex_wait_outcome
    libc.src.__support.threads.mutex_common
    libc.src.__support.threads.sleep
    libc.src.__support.time.abs_timeout
    libc.src.__support.time.units
)
