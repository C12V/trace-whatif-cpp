CXX := g++
CXXFLAGS := -std=c++20 -O2 -Wall -Wextra -Iinclude -pthread
LDFLAGS := -pthread -lm

LIB_SRCS := \
	src/json_stream.cpp \
	src/dag.cpp \
	src/ddsketch.cpp \
	src/engine.cpp \
	src/contention.cpp \
	src/svg_export.cpp

LIB_OBJS := $(patsubst src/%.cpp,build/%.o,$(LIB_SRCS))
MAIN_OBJ := build/main.o
TEST_OBJ := build/test_whatif.o

BIN := build/trace-whatif
TEST_BIN := build/test_whatif

.PHONY: all test clean

all: $(BIN)

build:
	mkdir -p build

build/%.o: src/%.cpp | build
	$(CXX) $(CXXFLAGS) -c $< -o $@

build/test_whatif.o: tests/test_whatif.cpp | build
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(BIN): $(LIB_OBJS) $(MAIN_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS)

$(TEST_BIN): $(LIB_OBJS) $(TEST_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS)

test: $(TEST_BIN)
	./$(TEST_BIN)

clean:
	rm -rf build
