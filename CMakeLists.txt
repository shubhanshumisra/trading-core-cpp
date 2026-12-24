cmake_minimum_required(VERSION 3.24)
project(n2_trading_core CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()
set(CMAKE_CXX_FLAGS_RELEASE "-O3 -march=native -DNDEBUG")
add_compile_options(-Wall -Wextra -Wno-unused-parameter)

option(TC_BUILD_TESTS "build googletest + rapidcheck tests" ON)

# ---- core library (header-mostly) ---------------------------------------
add_library(tc STATIC
  src/itch.cpp
  src/receiver.cpp
  src/affinity.cpp
  src/eventlog.cpp)
target_include_directories(tc PUBLIC ${CMAKE_SOURCE_DIR}/include)
find_package(Threads REQUIRED)
target_link_libraries(tc PUBLIC Threads::Threads)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  # io_uring backend (UNTESTED on the dev machine, which is macOS)
  find_library(URING_LIB uring)
  if(URING_LIB)
    target_compile_definitions(tc PUBLIC TC_HAVE_LIBURING=1)
    target_link_libraries(tc PUBLIC ${URING_LIB})
  endif()
  find_library(NUMA_LIB numa)
  if(NUMA_LIB)
    target_compile_definitions(tc PUBLIC TC_HAVE_NUMA=1)
    target_link_libraries(tc PUBLIC ${NUMA_LIB})
  endif()
endif()

# ---- tools ----------------------------------------------------------------
foreach(t gen_itch bench_decoder bench_book bench_ring tcreplay feed_demo check_itch)
  add_executable(${t} tools/${t}.cpp)
  target_link_libraries(${t} PRIVATE tc)
endforeach()

# ---- tests ----------------------------------------------------------------
if(TC_BUILD_TESTS)
  enable_testing()
  find_package(GTest REQUIRED)
  include(FetchContent)
  set(RC_ENABLE_GTEST ON CACHE BOOL "" FORCE)
  FetchContent_Declare(rapidcheck
    GIT_REPOSITORY https://github.com/emil-e/rapidcheck.git
    GIT_TAG master
    GIT_SHALLOW TRUE)
  FetchContent_MakeAvailable(rapidcheck)

  add_executable(unit_tests
    tests/test_itch.cpp
    tests/test_book.cpp
    tests/test_gapfill.cpp
    tests/test_ring.cpp
    tests/test_eventlog.cpp
    tests/test_feedbook.cpp)
  target_link_libraries(unit_tests PRIVATE tc GTest::gtest GTest::gtest_main)
  add_test(NAME unit_tests COMMAND unit_tests)

  add_executable(prop_tests tests/prop_book.cpp)
  target_link_libraries(prop_tests PRIVATE tc rapidcheck rapidcheck_gtest GTest::gtest GTest::gtest_main)
  add_test(NAME prop_tests COMMAND prop_tests)

  add_test(NAME replay_bitexact COMMAND ${CMAKE_SOURCE_DIR}/scripts/replay_test.sh $<TARGET_FILE:tcreplay>)
endif()
