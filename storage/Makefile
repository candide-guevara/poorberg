CXX ?= g++
CXXFLAGS ?= -std=c++20 -O2 -g -Wall -Wextra -Werror
DEFAULT_BUILD_DIR := /tmp/poorberg
BUILD_DIR := $(DEFAULT_BUILD_DIR)
# Convenience symlink to DEFAULT_BUILD_DIR, left alone when BUILD_DIR is overridden.
BUILD_LINK := build

ABSL_PKGS := absl_status absl_statusor absl_status_builder absl_strings absl_synchronization absl_check absl_log absl_flat_hash_map absl_flat_hash_set
TEST_PKGS := gtest gmock gtest_main absl_status_matchers

LIB_CFLAGS := $(shell pkg-config --cflags $(ABSL_PKGS) libcrypto)
LIB_LDLIBS := $(shell pkg-config --libs $(ABSL_PKGS) libcrypto)
TEST_CFLAGS := $(shell pkg-config --cflags $(TEST_PKGS))
TEST_LDLIBS := $(shell pkg-config --libs $(TEST_PKGS))

LIB_SRCS := mmap_file.cc idtree_table.cc
TEST_SRCS := mmap_file_test.cc idtree_table_test.cc

LIB_OBJS := $(LIB_SRCS:%.cc=$(BUILD_DIR)/%.o)
TESTS := $(TEST_SRCS:%.cc=$(BUILD_DIR)/%)

.PHONY: all test clean
.SECONDARY:

all: $(LIB_OBJS) $(TESTS)

test: $(TESTS)
	@for t in $(TESTS); do echo "== $$t"; $$t || exit 1; done

$(BUILD_DIR)/%.o: %.cc | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(LIB_CFLAGS) -MMD -MP -c $< -o $@

$(BUILD_DIR)/%_test.o: %_test.cc | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(LIB_CFLAGS) $(TEST_CFLAGS) -MMD -MP -c $< -o $@

$(BUILD_DIR)/%_test: $(BUILD_DIR)/%_test.o $(LIB_OBJS)
	$(CXX) $(CXXFLAGS) $^ $(TEST_LDLIBS) $(LIB_LDLIBS) -o $@

$(BUILD_DIR):
	mkdir -p $@
	$(if $(filter $(DEFAULT_BUILD_DIR),$@),ln -sfn $@ $(BUILD_LINK))

clean:
	rm -rf $(BUILD_DIR) $(BUILD_LINK)

-include $(wildcard $(BUILD_DIR)/*.d)
