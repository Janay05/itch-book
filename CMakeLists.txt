cmake_minimum_required(VERSION 3.20)
project(itch_book LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

option(ITCH_NATIVE "Build with -march=native" ON)
option(ITCH_SANITIZE "Build tests with ASan and UBSan" OFF)

# The MPMC ring buffer (github.com/Janay05/Lock-Free-MPMC-Ring-Buffer), pinned.
# Set MPMC_DIR to a local checkout to build offline.
set(MPMC_DIR "" CACHE PATH "Local checkout of the MPMC ring buffer")
if(MPMC_DIR)
  set(mpmc_SOURCE_DIR ${MPMC_DIR})
else()
  include(FetchContent)
  FetchContent_Declare(mpmc
    GIT_REPOSITORY https://github.com/Janay05/Lock-Free-MPMC-Ring-Buffer.git
    GIT_TAG 2b1e200258ef022b76807b29306ebd2cd9e4e6e3
    SOURCE_SUBDIR no-build)  # headers only; don't build its tests/benchmarks
  FetchContent_MakeAvailable(mpmc)
endif()

add_library(itch INTERFACE)
target_include_directories(itch INTERFACE include ${mpmc_SOURCE_DIR}/include)
target_compile_options(itch INTERFACE -Wall -Wextra -Wpedantic)
if(ITCH_NATIVE)
  target_compile_options(itch INTERFACE -march=native)
endif()
find_package(Threads REQUIRED)
target_link_libraries(itch INTERFACE Threads::Threads)

add_executable(itch_replay src/itch_replay.cpp)
target_link_libraries(itch_replay PRIVATE itch)

enable_testing()
add_executable(test_book tests/test_book.cpp)
target_link_libraries(test_book PRIVATE itch)
if(ITCH_SANITIZE)
  target_compile_options(test_book PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -O1)
  target_link_options(test_book PRIVATE -fsanitize=address,undefined)
endif()
add_test(NAME test_book COMMAND test_book)
