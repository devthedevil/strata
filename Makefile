# Strata build. Plain make and a C++17 compiler; no third-party dependencies.
CXX      ?= g++
CXXSTD   ?= -std=c++17
OPT      ?= -O2
WARN     := -Wall -Wextra -Wno-unused-parameter
CXXFLAGS ?= $(CXXSTD) $(OPT) $(WARN) -pthread
LDFLAGS  ?= -pthread

BUILD    := build
LIBSRC   := $(filter-out src/cmd/%,$(wildcard src/*/*.cc))
LIBOBJ   := $(patsubst src/%.cc,$(BUILD)/obj/%.o,$(LIBSRC))
DEPS     := $(LIBOBJ:.o=.d)

BINS     := $(BUILD)/cellsrv $(BUILD)/stratactl
TESTS    := $(BUILD)/codec_test $(BUILD)/storage_test $(BUILD)/cluster_test
BENCH    := $(BUILD)/scan_bench

JAVA_SRC := $(wildcard java/com/strata/client/*.java)
JAVA_OUT := $(BUILD)/java

.PHONY: all clean test bench java check fmt-check

all: $(BINS) $(TESTS) $(BENCH)

$(BUILD)/obj/%.o: src/%.cc
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -MMD -MP -c $< -o $@

$(BUILD)/cellsrv: src/cmd/cellsrv.cc $(LIBOBJ)
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS)

$(BUILD)/stratactl: src/cmd/stratactl.cc $(LIBOBJ)
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS)

$(BUILD)/%_test: test/%_test.cc $(LIBOBJ)
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS)

$(BUILD)/scan_bench: bench/scan_bench.cc $(LIBOBJ)
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS)

# The Java tier builds with javac alone; it has no external dependencies either.
java: $(JAVA_OUT)/.stamp
$(JAVA_OUT)/.stamp: $(JAVA_SRC)
	@mkdir -p $(JAVA_OUT)
	javac -d $(JAVA_OUT) $(JAVA_SRC)
	@touch $@

test: $(TESTS)
	@set -e; for t in $(TESTS); do echo; $$t; done

bench: $(BENCH)
	$(BENCH)

# Everything CI runs.
check: test java
	@echo "all checks passed"

clean:
	rm -rf $(BUILD)

-include $(DEPS)
