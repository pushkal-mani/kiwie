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

# Library: all C++ storage code
add_library(db_storage
  src/internal_key.cpp
  src/crc32c.cpp
  src/wal.cpp
)
target_include_directories(db_storage PUBLIC include)

enable_testing()

function(db_add_test name)
  add_executable(${name} tests/${name}.cpp)
  target_link_libraries(${name} PRIVATE db_storage GTest::gtest_main)
  add_test(NAME ${name} COMMAND ${name})
endfunction()

db_add_test(internal_key_test)
db_add_test(crc32c_test)
db_add_test(wal_test)


# Clang 21+ warns about char8_t → char32_t implicit conversion inside
# gtest-printers.h. Suppress only for gtest targets, not our code.
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  target_compile_options(gtest PRIVATE -Wno-character-conversion)
  target_compile_options(gtest_main PRIVATE -Wno-character-conversion)
endif()