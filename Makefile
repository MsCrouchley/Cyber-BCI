CXX      ?= clang++
CXXFLAGS := -std=c++20 -O2 -Wall -Wextra -Wpedantic -Werror -Iinclude
BIN_DIR  := bin

SIM_BIN  := $(BIN_DIR)/cyber_bci_sim
TEST_BIN := $(BIN_DIR)/cyber_bci_tests

HEADERS  := $(wildcard include/cyber_bci/*.hpp)

.PHONY: all run test test-tools triage triage-dry-run clean

all: $(SIM_BIN) $(TEST_BIN)

$(BIN_DIR):
	mkdir -p $(BIN_DIR)

$(SIM_BIN): src/main.cpp $(HEADERS) | $(BIN_DIR)
	$(CXX) $(CXXFLAGS) src/main.cpp -o $(SIM_BIN)

$(TEST_BIN): tests/test_pipeline.cpp $(HEADERS) | $(BIN_DIR)
	$(CXX) $(CXXFLAGS) tests/test_pipeline.cpp -o $(TEST_BIN)

run: $(SIM_BIN)
	./$(SIM_BIN)

test: $(TEST_BIN) test-tools
	./$(TEST_BIN)

# Offline tests for the host-side Grok triage tool (no network, no API key)
test-tools:
	python3 -m unittest discover -s tools -p 'test_*.py'

# Simulate implant faults and have Grok diagnose them (needs XAI_API_KEY)
triage: $(SIM_BIN)
	./$(SIM_BIN) --ch64-only --json --inject-faults | python3 tools/grok_triage.py

# Show the exact request the triage tool would send, without sending it
triage-dry-run: $(SIM_BIN)
	./$(SIM_BIN) --ch64-only --json --inject-faults | python3 tools/grok_triage.py --dry-run

clean:
	rm -rf $(BIN_DIR) build tools/__pycache__
