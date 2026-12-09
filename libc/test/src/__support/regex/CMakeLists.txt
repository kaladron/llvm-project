add_libc_test(
  dfa_cache_test
  ENV
    LIBOMPTARGET_STACK_SIZE=8192
  SUITE
    libc-support-tests
  SRCS
    dfa_cache_test.cpp
  DEPENDS
    libc.hdr.regex_macros
    libc.hdr.stdint_proxy
    libc.hdr.types.size_t
    libc.src.__support.CPP.string_view
    libc.src.__support.error_or
    libc.src.__support.macros.attributes
    libc.src.__support.regex.regex_dfa_cache
    libc.src.__support.regex.regex_expr_pool
    libc.src.__support.regex.regex_internal
    libc.src.__support.regex.regex_matcher
    libc.src.__support.regex.regex_parser
  CXX_STANDARD
    20
)

add_libc_test(
  expr_test
  # Iterative alternation keeps spine buffers on the stack, so even small
  # coalescing cases can exceed the default 3 KiB NVPTX device stack.
  ENV
    LIBOMPTARGET_STACK_SIZE=8192
  SUITE
    libc-support-tests
  HDRS
    expr_builder.h
  SRCS
    expr_test.cpp
  DEPENDS
    libc.hdr.regex_macros
    libc.hdr.stdint_proxy
    libc.hdr.types.size_t
    libc.src.__support.error_or
    libc.src.__support.macros.config
    libc.src.__support.regex.regex_expr_pool
  CXX_STANDARD
    20
)

add_libc_test(
  matcher_test
  # Iterative alternation spine buffers in the RFC grammar case exceed the
  # default 3 KiB NVPTX device stack.
  ENV
    LIBOMPTARGET_STACK_SIZE=8192
  SUITE
    libc-support-tests
  SRCS
    matcher_test.cpp
  DEPENDS
    libc.hdr.regex_macros
    libc.src.__support.CPP.string_view
    libc.src.__support.error_or
    libc.src.__support.regex.regex_expr_pool
    libc.src.__support.regex.regex_internal
    libc.src.__support.regex.regex_matcher
    libc.src.__support.regex.regex_parser
  CXX_STANDARD
    20
)

add_libc_test(
  matcher_limits_test
  # Deep derivative walks and alternation normalization exceed the default
  # 3 KiB NVPTX device stack on some GPUs.
  ENV
    LIBOMPTARGET_STACK_SIZE=16384
  SUITE
    libc-support-tests
  HDRS
    expr_builder.h
  SRCS
    matcher_limits_test.cpp
  DEPENDS
    libc.hdr.regex_macros
    libc.hdr.stdint_proxy
    libc.hdr.types.size_t
    libc.src.__support.CPP.string_view
    libc.src.__support.error_or
    libc.src.__support.macros.config
    libc.src.__support.regex.regex_expr_pool
    libc.src.__support.regex.regex_matcher
    libc.src.__support.regex.regex_parser
  CXX_STANDARD
    20
)

add_libc_test(
  matcher_exhaustion_test
  # match_span() needs more stack than the derivative walks for which
  # matcher_limits_test raises the default 3 KiB NVPTX device stack.
  ENV
    LIBOMPTARGET_STACK_SIZE=16384
  SUITE
    libc-support-tests
  HDRS
    expr_builder.h
  SRCS
    matcher_exhaustion_test.cpp
  DEPENDS
    libc.hdr.regex_macros
    libc.hdr.stdint_proxy
    libc.hdr.types.size_t
    libc.src.__support.error_or
    libc.src.__support.macros.config
    libc.src.__support.regex.regex_expr_pool
    libc.src.__support.regex.regex_matcher
    libc.src.__support.regex.regex_parser
  CXX_STANDARD
    20
)
