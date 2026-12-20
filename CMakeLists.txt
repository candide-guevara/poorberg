cmake_minimum_required(VERSION 3.29)
project(poorberg LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_LINKER_TYPE LLD)

# Convenience symlink to the folder holding the build of every preset.
cmake_path(GET CMAKE_BINARY_DIR PARENT_PATH BUILD_ROOT)
file(CREATE_LINK ${BUILD_ROOT} ${CMAKE_SOURCE_DIR}/build SYMBOLIC)

# Applies to the dependencies too.
add_compile_options(-fno-exceptions $<$<COMPILE_LANGUAGE:CXX>:-stdlib=libc++>)
add_link_options(-stdlib=libc++)

enable_testing()

# Third party libraries are built from source with the same compiler and flags as our code
# (abseil's ABI depends on them, eg. sanitizers change the hash tables layout).
include(FetchContent)
FetchContent_Declare(googletest
  GIT_REPOSITORY https://github.com/google/googletest.git
  GIT_TAG v1.18.0
  GIT_SHALLOW TRUE
  EXCLUDE_FROM_ALL)
FetchContent_Declare(abseil-cpp
  GIT_REPOSITORY https://github.com/abseil/abseil-cpp.git
  GIT_TAG 20260817.0
  GIT_SHALLOW TRUE
  EXCLUDE_FROM_ALL)
FetchContent_Declare(benchmark
  GIT_REPOSITORY https://github.com/google/benchmark.git
  GIT_TAG v1.9.5
  GIT_SHALLOW TRUE
  EXCLUDE_FROM_ALL)

set(INSTALL_GTEST OFF)
# abseil's test helpers (status matchers) need gtest.
set(ABSL_PROPAGATE_CXX_STD ON)
set(ABSL_BUILD_TEST_HELPERS ON)
set(ABSL_USE_EXTERNAL_GOOGLETEST ON)
set(BENCHMARK_ENABLE_TESTING OFF)
set(BENCHMARK_ENABLE_GTEST_TESTS OFF)
set(BENCHMARK_ENABLE_WERROR OFF)
set(BENCHMARK_ENABLE_INSTALL OFF)
FetchContent_MakeAvailable(googletest abseil-cpp benchmark)
# It warns at runtime otherwise.
target_compile_definitions(benchmark PRIVATE NDEBUG)

find_package(OpenSSL REQUIRED COMPONENTS Crypto)
find_package(SQLite3 REQUIRED)

# Only for our code, set after the dependencies were added.
option(POORBERG_LTO "Enable link time optimization" OFF)
set(CMAKE_INTERPROCEDURAL_OPTIMIZATION ${POORBERG_LTO})
add_compile_options(-Wall -Wextra -Werror)

add_subdirectory(storage)

# `format` rewrites our sources in place, `check-format` fails if one of them is not formatted.
find_program(CLANG_FORMAT clang-format REQUIRED)
file(GLOB_RECURSE FORMAT_SOURCES CONFIGURE_DEPENDS
  ${PROJECT_SOURCE_DIR}/*.cc ${PROJECT_SOURCE_DIR}/*.h ${PROJECT_SOURCE_DIR}/*.proto)
add_custom_target(format COMMAND ${CLANG_FORMAT} -i ${FORMAT_SOURCES})
add_custom_target(check-format COMMAND ${CLANG_FORMAT} --dry-run -Werror ${FORMAT_SOURCES})

# `tidy` fails on any clang-tidy finding in our code. Test code (tests and benchmarks) only gets the
# static analyzer checks.
find_program(RUN_CLANG_TIDY run-clang-tidy REQUIRED)
set(TIDY_ARGS -p ${CMAKE_BINARY_DIR} -quiet -warnings-as-errors=* -header-filter=^${PROJECT_SOURCE_DIR}/)
set(TEST_CODE_REGEX "_(test|bench)\\.cc$")
add_custom_target(tidy
  COMMAND ${RUN_CLANG_TIDY} ${TIDY_ARGS} "^${PROJECT_SOURCE_DIR}/(?!.*${TEST_CODE_REGEX})"
  COMMAND ${RUN_CLANG_TIDY} ${TIDY_ARGS} -checks=-concurrency-*,-performance-* "^${PROJECT_SOURCE_DIR}/.*${TEST_CODE_REGEX}"
  WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}
  USES_TERMINAL VERBATIM)
