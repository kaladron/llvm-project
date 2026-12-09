if(TARGET libc.src.regex.regcomp.__internal__ AND
   TARGET libc.src.regex.regexec.__internal__ AND
   TARGET libc.src.regex.regfree.__internal__)
  add_executable(
    libc.benchmarks.regex.regex_benchmark
    EXCLUDE_FROM_ALL
    regex_benchmark.cpp
  )
  target_include_directories(
    libc.benchmarks.regex.regex_benchmark
    PRIVATE
      ${LIBC_SOURCE_DIR}
      ${LIBC_BUILD_DIR}
      ${LIBC_INCLUDE_DIR}
  )
  target_link_libraries(
    libc.benchmarks.regex.regex_benchmark
    PRIVATE
      libc.src.regex.regcomp.__internal__
      libc.src.regex.regexec.__internal__
      libc.src.regex.regfree.__internal__
      Threads::Threads
  )
  target_compile_features(
    libc.benchmarks.regex.regex_benchmark
    PRIVATE
      cxx_std_20
  )
  llvm_update_compile_flags(libc.benchmarks.regex.regex_benchmark)
endif()
