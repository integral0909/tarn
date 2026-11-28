cmake_minimum_required(VERSION 3.20)
project(tarn VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(TARN_WERROR "Treat warnings as errors" OFF)
option(TARN_SANITIZE "Build with AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(TARN_BUILD_BENCH "Build benchmark programs" ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

set(TARN_WARNINGS -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wno-sign-conversion)
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
  # These GCC diagnostics report false positives on standard library code
  # (std::optional, iterator adaptors) at higher optimization levels.
  list(APPEND TARN_WARNINGS -Wno-maybe-uninitialized)
  if(CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 13)
    list(APPEND TARN_WARNINGS -Wno-dangling-reference)
  endif()
endif()
if(TARN_WERROR)
  list(APPEND TARN_WARNINGS -Werror)
endif()

find_package(Threads REQUIRED)

file(GLOB_RECURSE TARN_LIB_SOURCES CONFIGURE_DEPENDS
  ${CMAKE_SOURCE_DIR}/src/util/*.cpp
  ${CMAKE_SOURCE_DIR}/src/analysis/*.cpp
  ${CMAKE_SOURCE_DIR}/src/index/*.cpp
  ${CMAKE_SOURCE_DIR}/src/search/*.cpp
  ${CMAKE_SOURCE_DIR}/src/server/*.cpp)

add_library(tarn_core STATIC ${TARN_LIB_SOURCES})
target_include_directories(tarn_core PUBLIC ${CMAKE_SOURCE_DIR}/src)
target_compile_options(tarn_core PRIVATE ${TARN_WARNINGS})
target_link_libraries(tarn_core PUBLIC Threads::Threads)

if(TARN_SANITIZE)
  target_compile_options(tarn_core PUBLIC -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=undefined)
  target_link_options(tarn_core PUBLIC -fsanitize=address,undefined)
endif()

if(EXISTS ${CMAKE_SOURCE_DIR}/src/cli/main.cpp)
  add_executable(tarn ${CMAKE_SOURCE_DIR}/src/cli/main.cpp)
  target_compile_options(tarn PRIVATE ${TARN_WARNINGS})
  target_link_libraries(tarn PRIVATE tarn_core)
endif()

enable_testing()
file(GLOB TARN_TEST_SOURCES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/*.cpp)
add_executable(tarn_tests ${TARN_TEST_SOURCES})
target_compile_options(tarn_tests PRIVATE ${TARN_WARNINGS})
target_compile_definitions(tarn_tests PRIVATE TARN_TEST_DATA_DIR="${CMAKE_SOURCE_DIR}/tests/data")
target_link_libraries(tarn_tests PRIVATE tarn_core)

# One CTest entry per test group so failures are easy to locate.
set(TARN_TEST_GROUPS utf8 crc json tokenizer unicode analyzer stemmer codec index merge recovery parser scoring search model http concurrency)
foreach(group ${TARN_TEST_GROUPS})
  add_test(NAME ${group} COMMAND tarn_tests ${group})
endforeach()

if(TARGET tarn)
  add_test(NAME cli COMMAND sh ${CMAKE_SOURCE_DIR}/tests/cli_test.sh $<TARGET_FILE:tarn>)
endif()

if(TARN_BUILD_BENCH AND EXISTS ${CMAKE_SOURCE_DIR}/bench/bench.cpp)
  add_executable(tarn_bench ${CMAKE_SOURCE_DIR}/bench/bench.cpp)
  target_compile_options(tarn_bench PRIVATE ${TARN_WARNINGS})
  target_link_libraries(tarn_bench PRIVATE tarn_core)
  add_executable(zipf_corpus ${CMAKE_SOURCE_DIR}/bench/zipf_corpus.cpp)
  target_compile_options(zipf_corpus PRIVATE ${TARN_WARNINGS})
endif()
