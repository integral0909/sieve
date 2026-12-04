cmake_minimum_required(VERSION 3.16)
project(sieve VERSION 0.1.0 LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

option(SIEVE_WERROR "Treat warnings as errors" OFF)
option(SIEVE_SANITIZE "Build with AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(SIEVE_FUZZER "Build the libFuzzer target (needs clang with libFuzzer)" OFF)
option(SIEVE_BUILD_TOOL "Build the sv command line tool" ON)
option(SIEVE_BUILD_TESTS "Build the tests" ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

function(sieve_warnings target)
  if(MSVC)
    target_compile_options(${target} PRIVATE /W3 /utf-8)
    target_compile_definitions(${target} PRIVATE _CRT_SECURE_NO_WARNINGS)
    if(SIEVE_WERROR)
      target_compile_options(${target} PRIVATE /WX)
    endif()
  else()
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Wconversion)
    if(SIEVE_WERROR)
      target_compile_options(${target} PRIVATE -Werror)
    endif()
  endif()
endfunction()

if(SIEVE_SANITIZE AND NOT MSVC)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all)
  add_link_options(-fsanitize=address,undefined)
endif()

if(SIEVE_FUZZER)
  include(CheckCSourceCompiles)
  set(CMAKE_REQUIRED_FLAGS "-fsanitize=fuzzer")
  check_c_source_compiles("
    #include <stddef.h>
    #include <stdint.h>
    int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n) { (void)d; (void)n; return 0; }"
    SIEVE_HAVE_LIBFUZZER)
  unset(CMAKE_REQUIRED_FLAGS)
  if(SIEVE_HAVE_LIBFUZZER)
    add_compile_options(-fsanitize=fuzzer-no-link,address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
  else()
    message(STATUS "libFuzzer not available; skipping the libFuzzer target")
  endif()
endif()

set(SIEVE_SOURCES
  src/api.c
  src/ast.c
  src/backtrack.c
  src/compile.c
  src/dfa.c
  src/literal.c
  src/onepass.c
  src/parse.c
  src/pikevm.c
  src/prefilter.c
  src/regex.c
  src/unicode_tables.c
  src/util.c
)

add_library(sieve STATIC ${SIEVE_SOURCES})
target_include_directories(sieve PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include
                                 PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
sieve_warnings(sieve)

if(SIEVE_BUILD_TOOL)
  find_package(Threads REQUIRED)
  add_executable(sv tool/sv.c tool/glob.c tool/ignore.c tool/platform.c)
  target_include_directories(sv PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(sv PRIVATE sieve Threads::Threads)
  if(WIN32)
    target_link_libraries(sv PRIVATE shell32)
  endif()
  sieve_warnings(sv)
endif()

if(SIEVE_BUILD_TESTS)
  enable_testing()
  add_executable(sieve_tests
    tests/cases.c
    tests/harness.c
    tests/ref.c
    tests/test_api.c
    tests/test_cases.c
    tests/test_literal.c
    tests/test_main.c
    tests/test_parse.c
    tests/test_patho.c
  )
  target_include_directories(sieve_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(sieve_tests PRIVATE sieve)
  sieve_warnings(sieve_tests)
  foreach(suite parse cases literal api patho)
    add_test(NAME ${suite} COMMAND sieve_tests ${suite})
  endforeach()

  add_executable(sieve_fuzz tests/fuzz_diff.c tests/harness.c tests/ref.c)
  target_include_directories(sieve_fuzz PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(sieve_fuzz PRIVATE sieve)
  sieve_warnings(sieve_fuzz)
  add_test(NAME fuzz_short COMMAND sieve_fuzz 3000 1)

  if(SIEVE_BUILD_TOOL)
    add_executable(sv_unit tests/test_tool.c tool/glob.c tool/ignore.c tool/platform.c)
    target_link_libraries(sv_unit PRIVATE Threads::Threads)
    if(WIN32)
      target_link_libraries(sv_unit PRIVATE shell32)
    endif()
    sieve_warnings(sv_unit)
    add_test(NAME tool_unit COMMAND sv_unit)
    find_package(Python3 COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
      add_test(NAME tool_cli COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_sv.py $<TARGET_FILE:sv>)
    endif()
  endif()
endif()

if(SIEVE_FUZZER AND SIEVE_HAVE_LIBFUZZER)
  add_executable(sieve_libfuzzer fuzz/fuzz_regex.c)
  target_include_directories(sieve_libfuzzer PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_options(sieve_libfuzzer PRIVATE -fsanitize=fuzzer)
  target_link_libraries(sieve_libfuzzer PRIVATE sieve)
endif()
