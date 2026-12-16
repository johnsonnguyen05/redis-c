CXX      ?= c++
OPTFLAGS ?= -O2
SANFLAGS ?=
override CXXFLAGS += -std=c++17 -Wall -Wextra -Wpedantic -MMD -MP $(OPTFLAGS) $(SANFLAGS)
override LDFLAGS  += $(SANFLAGS)

SRCS  := $(wildcard src/*.cpp)
BUILD ?= build/release
OBJS  := $(SRCS:src/%.cpp=$(BUILD)/%.o)
BIN   ?= redis-c

.PHONY: all debug test test-debug bench clean

all: $(BIN)

$(BIN): $(OBJS)
	$(CXX) $(CXXFLAGS) $(OBJS) -o $@ $(LDFLAGS)

$(BUILD)/%.o: src/%.cpp
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -c $< -o $@

# Sanitizer build (AddressSanitizer + UndefinedBehaviorSanitizer by default;
# override with e.g. `make debug SANITIZERS=undefined`).
SANITIZERS ?= address,undefined
debug:
	$(MAKE) BUILD=build/debug BIN=redis-c-debug OPTFLAGS="-O1 -g -fno-omit-frame-pointer" \
		SANFLAGS="-fsanitize=$(SANITIZERS) -fno-sanitize-recover=all"

test: $(BIN)
	python3 tests/test_server.py --binary ./$(BIN)

test-debug: debug
	python3 tests/test_server.py --binary ./redis-c-debug

bench: $(BIN)
	./scripts/bench.sh ./$(BIN)

clean:
	rm -rf build redis-c redis-c-debug

-include $(OBJS:.o=.d)
