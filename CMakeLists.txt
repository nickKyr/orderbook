cmake_minimum_required(VERSION 3.20)
project(orderbook CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

# Sanitizers: -DOB_SANITIZE=address,undefined  or  -DOB_SANITIZE=thread
set(OB_SANITIZE "" CACHE STRING "Sanitizer list passed to -fsanitize=, or empty")

add_library(ob_warnings INTERFACE)
target_compile_options(ob_warnings INTERFACE -Wall -Wextra -Wpedantic -Werror)
if(OB_SANITIZE)
  add_compile_options(-fsanitize=${OB_SANITIZE} -fno-sanitize-recover=all -fno-omit-frame-pointer -g)
  add_link_options(-fsanitize=${OB_SANITIZE})
endif()

find_package(Threads REQUIRED)

# Header-only library: everything in src/ is included as "header.hpp".
add_library(orderbook INTERFACE)
target_include_directories(orderbook INTERFACE src)

add_executable(main_demo src/main.cpp)
target_link_libraries(main_demo PRIVATE orderbook ob_warnings Threads::Threads)

add_executable(benchmark_lookup src/benchmark_lookup.cpp)
target_link_libraries(benchmark_lookup PRIVATE orderbook ob_warnings)

add_executable(benchmark_best_price src/benchmark_best_price.cpp)
target_link_libraries(benchmark_best_price PRIVATE orderbook ob_warnings)

# ---- tests ----
include(FetchContent)
FetchContent_Declare(googletest
  URL https://github.com/google/googletest/archive/refs/tags/v1.14.0.tar.gz
  URL_HASH SHA256=8ad598c73ad796e0d8280b082cebd82a630d73e73cd3c70057938a6501bba5d7
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googletest)

enable_testing()
add_executable(unit_tests tests/order_book_test.cpp tests/concurrency_test.cpp)
target_link_libraries(unit_tests PRIVATE orderbook ob_warnings GTest::gtest_main Threads::Threads)
include(GoogleTest)
# PRE_TEST: list the tests when ctest runs, not as a build step. Running the
# binary during the build breaks sanitizer builds on machines where the
# sanitizer runtime cannot start (e.g. CI runners with high ASLR entropy).
gtest_discover_tests(unit_tests DISCOVERY_MODE PRE_TEST)
