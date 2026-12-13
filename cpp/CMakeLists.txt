cmake_minimum_required(VERSION 3.20)
project(project_db LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Warnings
add_compile_options(-Wall -Wextra -Wpedantic -Werror)

# GoogleTest
include(FetchContent)
FetchContent_Declare(
  googletest
  URL https://github.com/google/googletest/archive/refs/tags/v1.14.0.zip
)
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googletest)

# Library: internal_key.cpp
add_library(db_internal_key src/internal_key.cpp)
target_include_directories(db_internal_key PUBLIC include)

# Test executable
enable_testing()
add_executable(internal_key_test tests/internal_key_test.cpp)
target_link_libraries(internal_key_test PRIVATE db_internal_key GTest::gtest_main)
add_test(NAME internal_key_test COMMAND internal_key_test)

target_sources(db_internal_key PRIVATE src/crc32c.cpp)

add_executable(crc32c_test tests/crc32c_test.cpp)
target_link_libraries(crc32c_test PRIVATE db_internal_key GTest::gtest_main)
add_test(NAME crc32c_test COMMAND crc32c_test)

# Clang 21+ warns about char8_t → char32_t implicit conversion inside
# gtest-printers.h. It is a benign internal warning; suppress it for the
# gtest targets only, not for our code.
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  target_compile_options(gtest PRIVATE -Wno-character-conversion)
  target_compile_options(gtest_main PRIVATE -Wno-character-conversion)
endif()