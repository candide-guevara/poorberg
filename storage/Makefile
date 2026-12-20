# Usage:
#   make [all|test]   build / run the tests (FLAVOR=release by default)
#   make asan         run the tests with address + undefined behavior sanitizers
#   make bench        run the benchmarks against sqlite (release flavor, BENCH_ARGS are passed through)
#   make clean        remove our objects for the current FLAVOR, keep the dependencies
#   make distclean    remove everything, dependencies included

BUILD_ROOT := /var/tmp/poorberg
# Convenience symlink to BUILD_ROOT.
BUILD_LINK := ../build
FLAVOR ?= release

ifeq ($(FLAVOR),release)
  CXX := g++
  OPT_FLAGS := -O2 -g
  # Only for our code: lets the compiler devirtualize the storage interfaces.
  LTO_FLAGS := -flto=auto
else ifeq ($(FLAVOR),asan)
  # GCC rejects some abseil constexpr code under -fsanitize=undefined.
  CXX := clang++
  OPT_FLAGS := -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all
else
  $(error unknown FLAVOR '$(FLAVOR)', expected release or asan)
endif

# Includes are rooted at this folder, eg. `#include "raw/storage.h"`.
CXXFLAGS := -std=c++20 $(OPT_FLAGS) $(LTO_FLAGS) -Wall -Wextra -Werror -I.
BUILD_DIR := $(BUILD_ROOT)/$(FLAVOR)

# Third party libraries are built from source with the same compiler and flags as our code
# (abseil's ABI depends on them, eg. sanitizers change the hash tables layout).
# Sources are shared between flavors, each flavor has its own build of them.
SRC_DIR := $(BUILD_ROOT)/src
DEPS_DIR := $(BUILD_DIR)/deps
ABSL_TAG := 20260817.0
GTEST_TAG := v1.18.0
BENCH_TAG := v1.9.5
ABSL_SRC := $(SRC_DIR)/abseil-cpp-$(ABSL_TAG)
GTEST_SRC := $(SRC_DIR)/googletest-$(GTEST_TAG)
ABSL_STAMP := $(DEPS_DIR)/.abseil-cpp-$(ABSL_TAG)
GTEST_STAMP := $(DEPS_DIR)/.googletest-$(GTEST_TAG)
BENCH_SRC := $(SRC_DIR)/benchmark-$(BENCH_TAG)
BENCH_STAMP := $(DEPS_DIR)/.benchmark-$(BENCH_TAG)

CMAKE_FLAGS := -G Ninja -Wno-dev \
  -DCMAKE_BUILD_TYPE= \
  -DCMAKE_CXX_COMPILER=$(CXX) \
  "-DCMAKE_CXX_FLAGS=$(OPT_FLAGS)" \
  -DCMAKE_CXX_STANDARD=20 \
  -DCMAKE_INSTALL_PREFIX=$(DEPS_DIR) \
  -DCMAKE_INSTALL_LIBDIR=lib \
  -DCMAKE_PREFIX_PATH=$(DEPS_DIR)

ABSL_PKGS := absl_status absl_statusor absl_status_builder absl_strings absl_synchronization \
             absl_check absl_log absl_flat_hash_map absl_flat_hash_set
TEST_PKGS := gtest gmock gtest_main absl_status_matchers

# Only look at our own builds of the dependencies, never the system ones.
DEPS_PKG_CONFIG := PKG_CONFIG_LIBDIR=$(DEPS_DIR)/lib/pkgconfig pkg-config
# Deferred (`=`) since the .pc files only exist once the dependencies are built.
LIB_CFLAGS = $(shell $(DEPS_PKG_CONFIG) --cflags $(ABSL_PKGS))
TEST_CFLAGS = $(shell $(DEPS_PKG_CONFIG) --cflags $(TEST_PKGS))
TEST_LDLIBS = $(shell $(DEPS_PKG_CONFIG) --static --libs $(TEST_PKGS) $(ABSL_PKGS))
BENCH_CFLAGS = $(shell $(DEPS_PKG_CONFIG) --cflags benchmark) $(shell pkg-config --cflags sqlite3)
BENCH_LDLIBS = $(shell $(DEPS_PKG_CONFIG) --static --libs benchmark $(ABSL_PKGS)) $(shell pkg-config --libs sqlite3)
# OpenSSL and SQLite are C libraries, the system ones are fine.
CRYPTO_LDLIBS := $(shell pkg-config --libs libcrypto)

LIB_SRCS := $(addprefix raw/,mmap_file.cc idtree_table.cc idtree.cc storage.cc compaction.cc)
TEST_SRCS := $(addprefix raw/,mmap_file_test.cc idtree_table_test.cc idtree_test.cc storage_test.cc compaction_test.cc)

LIB_OBJS := $(LIB_SRCS:%.cc=$(BUILD_DIR)/%.o)
TESTS := $(TEST_SRCS:%.cc=$(BUILD_DIR)/%)
BENCH := $(BUILD_DIR)/raw/storage_bench

.PHONY: all test asan bench deps clean distclean
.SECONDARY:

all: $(LIB_OBJS) $(TESTS) | $(BUILD_LINK)

test: all
	@for t in $(TESTS); do echo "== $$t"; $$t || exit 1; done

asan:
	$(MAKE) FLAVOR=asan test

ifeq ($(FLAVOR),release)
bench: $(BENCH) | $(BUILD_LINK)
	$(BENCH) $(BENCH_ARGS)
else
bench:
	$(MAKE) FLAVOR=release bench
endif

deps: $(ABSL_STAMP)

$(BUILD_DIR)/%.o: %.cc | $(ABSL_STAMP)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) $(LIB_CFLAGS) -MMD -MP -c $< -o $@

$(BUILD_DIR)/%_test.o: %_test.cc | $(ABSL_STAMP)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) $(LIB_CFLAGS) $(TEST_CFLAGS) -MMD -MP -c $< -o $@

$(BUILD_DIR)/%_test: $(BUILD_DIR)/%_test.o $(LIB_OBJS)
	$(CXX) $(CXXFLAGS) $^ $(TEST_LDLIBS) $(CRYPTO_LDLIBS) -o $@

$(BUILD_DIR)/raw/storage_bench.o: raw/storage_bench.cc | $(ABSL_STAMP) $(BENCH_STAMP)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) $(LIB_CFLAGS) $(BENCH_CFLAGS) -MMD -MP -c $< -o $@

$(BENCH): $(BUILD_DIR)/raw/storage_bench.o $(LIB_OBJS)
	$(CXX) $(CXXFLAGS) $^ $(BENCH_LDLIBS) $(CRYPTO_LDLIBS) -o $@

$(ABSL_SRC):
	git clone -q -c advice.detachedHead=false --depth 1 --branch $(ABSL_TAG) \
	  https://github.com/abseil/abseil-cpp.git $@

$(GTEST_SRC):
	git clone -q -c advice.detachedHead=false --depth 1 --branch $(GTEST_TAG) \
	  https://github.com/google/googletest.git $@

$(GTEST_STAMP): | $(GTEST_SRC)
	cmake -S $(GTEST_SRC) -B $(DEPS_DIR)/build/googletest $(CMAKE_FLAGS) \
	  -DBUILD_GMOCK=ON -DINSTALL_GTEST=ON
	cmake --build $(DEPS_DIR)/build/googletest
	cmake --install $(DEPS_DIR)/build/googletest
	touch $@

$(BENCH_SRC):
	git clone -q -c advice.detachedHead=false --depth 1 --branch $(BENCH_TAG) \
	  https://github.com/google/benchmark.git $@

# NDEBUG only for the library, it warns at runtime otherwise.
$(BENCH_STAMP): | $(BENCH_SRC)
	cmake -S $(BENCH_SRC) -B $(DEPS_DIR)/build/benchmark $(CMAKE_FLAGS) "-DCMAKE_CXX_FLAGS=$(OPT_FLAGS) -DNDEBUG" \
	  -DBENCHMARK_ENABLE_TESTING=OFF -DBENCHMARK_ENABLE_GTEST_TESTS=OFF -DBENCHMARK_ENABLE_WERROR=OFF \
	  -DBENCHMARK_INSTALL_DOCS=OFF
	cmake --build $(DEPS_DIR)/build/benchmark
	cmake --install $(DEPS_DIR)/build/benchmark
	touch $@

# abseil's test helpers (status matchers) need gtest.
$(ABSL_STAMP): $(GTEST_STAMP) | $(ABSL_SRC)
	cmake -S $(ABSL_SRC) -B $(DEPS_DIR)/build/abseil-cpp $(CMAKE_FLAGS) \
	  -DABSL_PROPAGATE_CXX_STD=ON -DABSL_ENABLE_INSTALL=ON \
	  -DABSL_BUILD_TEST_HELPERS=ON -DABSL_USE_EXTERNAL_GOOGLETEST=ON -DABSL_FIND_GOOGLETEST=ON
	cmake --build $(DEPS_DIR)/build/abseil-cpp
	cmake --install $(DEPS_DIR)/build/abseil-cpp
	touch $@

$(BUILD_LINK):
	ln -sfn $(BUILD_ROOT) $@

clean:
	rm -f $(BUILD_DIR)/raw/*.o $(BUILD_DIR)/raw/*.d $(TESTS) $(BENCH)

distclean:
	rm -rf $(BUILD_ROOT) $(BUILD_LINK)

-include $(wildcard $(BUILD_DIR)/raw/*.d)
