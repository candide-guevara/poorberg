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

# Every folder of the repository gets a gitignored `Makefile` to build and test in place, see
# `etc/Makefile.in`. New folders only get one when CMake is rerun.
function(generate_makefile dir)
  # The targets are those of the closest folder with a `CMakeLists.txt`.
  set(DIR "${dir}")
  while(NOT EXISTS ${PROJECT_SOURCE_DIR}/${DIR}/CMakeLists.txt)
    cmake_path(GET DIR PARENT_PATH DIR)
  endwhile()
  if("${DIR}" STREQUAL "")
    set(NINJA_TARGET all)
  else()
    set(NINJA_TARGET ${DIR}/all)
  endif()
  configure_file(${PROJECT_SOURCE_DIR}/etc/Makefile.in ${PROJECT_SOURCE_DIR}/${dir}/Makefile @ONLY)
endfunction()
execute_process(COMMAND git ls-files --cached --others --exclude-standard
  WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}
  OUTPUT_VARIABLE REPO_FILES
  COMMAND_ERROR_IS_FATAL ANY)
string(REPLACE "\n" ";" REPO_FILES "${REPO_FILES}")
set(REPO_DIRS)
foreach(file ${REPO_FILES})
  cmake_path(GET file PARENT_PATH dir)
  while(NOT dir STREQUAL "")
    list(APPEND REPO_DIRS ${dir})
    cmake_path(GET dir PARENT_PATH dir)
  endwhile()
endforeach()
list(REMOVE_DUPLICATES REPO_DIRS)
generate_makefile("")
foreach(dir ${REPO_DIRS})
  generate_makefile(${dir})
endforeach()

# `format` rewrites our sources and markdown files in place, `check-format` fails if one of them is
# not formatted.
find_program(CLANG_FORMAT clang-format REQUIRED)
file(GLOB_RECURSE FORMAT_SOURCES CONFIGURE_DEPENDS
  ${PROJECT_SOURCE_DIR}/*.cc ${PROJECT_SOURCE_DIR}/*.h ${PROJECT_SOURCE_DIR}/*.proto)
# Markdown files are only rewrapped, see `etc/formatter/markdown_formatter.py`.
find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(FORMATTER_DIR ${PROJECT_SOURCE_DIR}/etc/formatter)
set(MARKDOWN_FORMATTER ${Python3_EXECUTABLE} ${FORMATTER_DIR}/markdown_formatter.py)
add_custom_target(format
  COMMAND ${CLANG_FORMAT} -i ${FORMAT_SOURCES}
  COMMAND ${MARKDOWN_FORMATTER}
  WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
add_custom_target(check-format
  COMMAND ${CLANG_FORMAT} --dry-run -Werror ${FORMAT_SOURCES}
  # clang-format only reindents comments, see `ReflowComments` in `.clang-format`.
  COMMAND ${Python3_EXECUTABLE} ${FORMATTER_DIR}/line_length_checker.py ${FORMAT_SOURCES}
  COMMAND ${MARKDOWN_FORMATTER} --check
  WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})

# `tidy` fails on any clang-tidy finding in our code, test code (tests and benchmarks) is skipped.
find_program(RUN_CLANG_TIDY run-clang-tidy REQUIRED)
add_custom_target(tidy
  COMMAND ${RUN_CLANG_TIDY} -p ${CMAKE_BINARY_DIR} -quiet -warnings-as-errors=*
    -header-filter=^${PROJECT_SOURCE_DIR}/ "^${PROJECT_SOURCE_DIR}/(?!.*_(test|bench)\\.cc$)"
  WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}
  USES_TERMINAL VERBATIM)
