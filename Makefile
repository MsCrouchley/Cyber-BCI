CXX      ?= clang++
CXXFLAGS := -std=c++20 -O2 -Wall -Wextra -Wpedantic -Werror -Iinclude
BIN_DIR  := bin

SIM_BIN  := $(BIN_DIR)/cyber_bci_sim
TEST_BIN := $(BIN_DIR)/cyber_bci_tests

HEADERS  := $(wildcard include/cyber_bci/*.hpp)

.PHONY: all run test clean

all: $(SIM_BIN) $(TEST_BIN)

$(BIN_DIR):
	mkdir -p $(BIN_DIR)

$(SIM_BIN): src/main.cpp $(HEADERS) | $(BIN_DIR)
	$(CXX) $(CXXFLAGS) src/main.cpp -o $(SIM_BIN)

$(TEST_BIN): tests/test_pipeline.cpp $(HEADERS) | $(BIN_DIR)
	$(CXX) $(CXXFLAGS) tests/test_pipeline.cpp -o $(TEST_BIN)

run: $(SIM_BIN)
	./$(SIM_BIN)

test: $(TEST_BIN)
	./$(TEST_BIN)

clean:
	rm -rf $(BIN_DIR) build
