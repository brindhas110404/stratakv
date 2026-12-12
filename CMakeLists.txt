cmake_minimum_required(VERSION 3.20)
project(emberkv VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

option(EMBERKV_BUILD_TESTS "Build unit tests" ON)
option(EMBERKV_BUILD_BENCH "Build benchmarks" ON)
set(EMBERKV_SANITIZER "" CACHE STRING "Sanitizer to enable: address, thread, or empty")

set(EMBERKV_WARNINGS -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wno-sign-conversion)

if(EMBERKV_SANITIZER STREQUAL "address")
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
  add_link_options(-fsanitize=address,undefined)
elseif(EMBERKV_SANITIZER STREQUAL "thread")
  add_compile_options(-fsanitize=thread -fno-omit-frame-pointer)
  add_link_options(-fsanitize=thread)
endif()

# ---------------- library ----------------
add_library(emberkv
  src/crc32c.cc
  src/db.cc
  src/memtable.cc
  src/status.cc
  src/wal.cc
)
target_include_directories(emberkv
  PUBLIC  ${CMAKE_CURRENT_SOURCE_DIR}/include
  PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_options(emberkv PRIVATE ${EMBERKV_WARNINGS})

include(FetchContent)

# ---------------- tests ----------------
if(EMBERKV_BUILD_TESTS)
  FetchContent_Declare(googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG        v1.15.2
    GIT_SHALLOW    TRUE)
  set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(googletest)

  enable_testing()
  add_executable(emberkv_tests
    tests/crash_test.cc
    tests/crc32c_test.cc
    tests/db_test.cc
    tests/skiplist_test.cc
    tests/wal_test.cc
  )
  target_include_directories(emberkv_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(emberkv_tests PRIVATE emberkv GTest::gtest_main)
  include(GoogleTest)
  gtest_discover_tests(emberkv_tests DISCOVERY_TIMEOUT 60)
endif()

# ---------------- benchmarks ----------------
if(EMBERKV_BUILD_BENCH)
  FetchContent_Declare(benchmark
    GIT_REPOSITORY https://github.com/google/benchmark.git
    GIT_TAG        v1.9.1
    GIT_SHALLOW    TRUE)
  set(BENCHMARK_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
  set(BENCHMARK_ENABLE_GTEST_TESTS OFF CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(benchmark)

  add_executable(emberkv_bench bench/db_bench.cc)
  target_link_libraries(emberkv_bench PRIVATE emberkv benchmark::benchmark)
endif()
