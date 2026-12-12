cmake_minimum_required(VERSION 3.20)
project(stratakv VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

option(STRATAKV_BUILD_TESTS "Build unit tests" ON)
option(STRATAKV_BUILD_BENCH "Build benchmarks" ON)
option(STRATAKV_COMPARE_LEVELDB "Download LevelDB and build the comparison benchmark" OFF)
set(STRATAKV_SANITIZER "" CACHE STRING "Sanitizer to enable: address, thread, or empty")

set(STRATAKV_WARNINGS -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wno-sign-conversion)

if(STRATAKV_SANITIZER STREQUAL "address")
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
  add_link_options(-fsanitize=address,undefined)
elseif(STRATAKV_SANITIZER STREQUAL "thread")
  add_compile_options(-fsanitize=thread -fno-omit-frame-pointer)
  add_link_options(-fsanitize=thread)
endif()

# ---------------- library ----------------
add_library(stratakv
  src/block_cache.cc
  src/bloom.cc
  src/compaction.cc
  src/crc32c.cc
  src/db.cc
  src/db_iter.cc
  src/file_util.cc
  src/iterator.cc
  src/manifest.cc
  src/memtable.cc
  src/status.cc
  src/table.cc
  src/table_builder.cc
  src/version.cc
  src/wal.cc
)
find_package(Threads REQUIRED)
target_link_libraries(stratakv PUBLIC Threads::Threads)
target_include_directories(stratakv
  PUBLIC  ${CMAKE_CURRENT_SOURCE_DIR}/include
  PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_options(stratakv PRIVATE ${STRATAKV_WARNINGS})

include(FetchContent)

# ---------------- tests ----------------
if(STRATAKV_BUILD_TESTS)
  FetchContent_Declare(googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG        v1.15.2
    GIT_SHALLOW    TRUE)
  set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(googletest)

  enable_testing()
  add_executable(stratakv_tests
    tests/block_cache_test.cc
    tests/bloom_test.cc
    tests/compaction_test.cc
    tests/crash_test.cc
    tests/crc32c_test.cc
    tests/db_test.cc
    tests/flush_test.cc
    tests/iterator_test.cc
    tests/manifest_test.cc
    tests/skiplist_test.cc
    tests/table_test.cc
    tests/wal_test.cc
  )
  target_include_directories(stratakv_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(stratakv_tests PRIVATE stratakv GTest::gtest_main)
  include(GoogleTest)
  gtest_discover_tests(stratakv_tests DISCOVERY_TIMEOUT 60)
endif()

# ---------------- benchmarks ----------------
if(STRATAKV_BUILD_BENCH)
  FetchContent_Declare(benchmark
    GIT_REPOSITORY https://github.com/google/benchmark.git
    GIT_TAG        v1.9.1
    GIT_SHALLOW    TRUE)
  set(BENCHMARK_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
  set(BENCHMARK_ENABLE_GTEST_TESTS OFF CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(benchmark)

  add_executable(stratakv_bench bench/db_bench.cc)
  target_link_libraries(stratakv_bench PRIVATE stratakv benchmark::benchmark)
endif()

# ---------------- StrataKV vs LevelDB (optional) ----------------
if(STRATAKV_COMPARE_LEVELDB)
  FetchContent_Declare(leveldb
    GIT_REPOSITORY https://github.com/google/leveldb.git
    GIT_TAG        1.23
    GIT_SHALLOW    TRUE)
  set(LEVELDB_BUILD_TESTS OFF CACHE BOOL "" FORCE)
  set(LEVELDB_BUILD_BENCHMARKS OFF CACHE BOOL "" FORCE)
  set(LEVELDB_INSTALL OFF CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(leveldb)

  add_executable(compare_leveldb bench/compare_leveldb.cc)
  target_link_libraries(compare_leveldb PRIVATE stratakv leveldb)
endif()
