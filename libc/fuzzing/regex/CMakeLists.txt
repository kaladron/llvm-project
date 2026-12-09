if(LLVM_LIBC_FULL_BUILD AND LLVM_LIBC_ENABLE_EXPERIMENTAL_ENTRYPOINTS)
  add_libc_fuzzer(
    regex_fuzz
    SRCS
      regex_fuzz.cpp
    DEPENDS
      libc.hdr.regex_macros
      libc.hdr.stdint_proxy
      libc.hdr.types.regex_t
      libc.hdr.types.regmatch_t
      libc.hdr.types.regoff_t
      libc.hdr.types.size_t
      libc.src.regex.regcomp
      libc.src.regex.regerror
      libc.src.regex.regexec
      libc.src.regex.regfree
  )
endif()
