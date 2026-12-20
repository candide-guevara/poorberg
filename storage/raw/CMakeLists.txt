add_library(storage_raw
  mmap_file.cc
  idtree_table.cc
  idtree.cc
  storage.cc
  compaction.cc)
# Includes are rooted at the storage folder, eg. `#include "raw/storage.h"`.
target_include_directories(storage_raw PUBLIC ${PROJECT_SOURCE_DIR}/storage)
target_link_libraries(storage_raw PUBLIC
  absl::check
  absl::flat_hash_map
  absl::flat_hash_set
  absl::function_ref
  absl::log
  absl::status
  absl::status_macros
  absl::statusor
  absl::strings
  absl::synchronization
  OpenSSL::Crypto)

foreach(test mmap_file_test idtree_table_test idtree_test storage_test compaction_test)
  add_executable(${test} ${test}.cc)
  target_link_libraries(${test} PRIVATE storage_raw absl::status_matchers absl::time GTest::gmock GTest::gtest_main)
  add_test(NAME ${test} COMMAND ${test})
endforeach()

# Compares `RawStorage` with SQLite.
add_executable(storage_bench EXCLUDE_FROM_ALL storage_bench.cc)
target_link_libraries(storage_bench PRIVATE storage_raw benchmark::benchmark SQLite3::SQLite3)
