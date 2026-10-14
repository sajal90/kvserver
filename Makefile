# Build, test and sanitizer targets. Needs g++ or clang++ (C++17), make and python3.

CXX      ?= g++
OPT      ?= -O2 -g
BUILD    ?= build
EXTRA_CXXFLAGS ?=
EXTRA_LDFLAGS  ?=

WARN     := -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wsign-conversion
CXXFLAGS_ALL := -std=c++17 $(OPT) $(WARN) -pthread -MMD -MP $(EXTRA_CXXFLAGS)
LDFLAGS_ALL  := -pthread $(EXTRA_LDFLAGS)

LIB_OBJ  := $(BUILD)/store.o $(BUILD)/protocol.o $(BUILD)/server.o

ASAN_FLAGS := -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer
TSAN_FLAGS := -fsanitize=thread -fno-omit-frame-pointer

.PHONY: all unit integration test asan tsan asan-test tsan-test lint clean

all: $(BUILD)/kvserver

$(BUILD)/kvserver: $(LIB_OBJ) $(BUILD)/main.o
	$(CXX) $^ $(LDFLAGS_ALL) -o $@

$(BUILD)/unit_tests: $(LIB_OBJ) $(BUILD)/unit_tests.o
	$(CXX) $^ $(LDFLAGS_ALL) -o $@

$(BUILD)/%.o: src/%.cpp | $(BUILD)
	$(CXX) $(CXXFLAGS_ALL) -c $< -o $@

$(BUILD)/unit_tests.o: tests/unit_tests.cpp | $(BUILD)
	$(CXX) $(CXXFLAGS_ALL) -Isrc -c $< -o $@

$(BUILD):
	mkdir -p $@

unit: $(BUILD)/unit_tests
	./$(BUILD)/unit_tests

integration: $(BUILD)/kvserver
	KV_SERVER=$(abspath $(BUILD)/kvserver) python3 -m unittest discover -s tests -v

test: unit integration

# Sanitizer builds live in their own directories (build/asan, build/tsan).
asan:
	$(MAKE) BUILD=build/asan OPT="-O1 -g" EXTRA_CXXFLAGS="$(ASAN_FLAGS)" EXTRA_LDFLAGS="$(ASAN_FLAGS)" \
		build/asan/kvserver build/asan/unit_tests

tsan:
	$(MAKE) BUILD=build/tsan OPT="-O1 -g" EXTRA_CXXFLAGS="$(TSAN_FLAGS)" EXTRA_LDFLAGS="$(TSAN_FLAGS)" \
		build/tsan/kvserver build/tsan/unit_tests

asan-test: asan
	./build/asan/unit_tests
	KV_SANITIZED=1 KV_SERVER=$(abspath build/asan/kvserver) python3 -m unittest discover -s tests -v

tsan-test: tsan
	./build/tsan/unit_tests
	KV_SANITIZED=1 KV_SERVER=$(abspath build/tsan/kvserver) python3 -m unittest discover -s tests -v

lint:
	ruff check .

clean:
	rm -rf build

-include $(wildcard $(BUILD)/*.d)
