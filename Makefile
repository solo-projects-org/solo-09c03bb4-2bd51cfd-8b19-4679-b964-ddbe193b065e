# Build the native phash engine. A scalar POPCNT build works on every x86-64
# target; AVX2 kernels carry per-function attributes and are dispatched at
# runtime via CPUID, so -mavx2 is intentionally not required globally.
CXX      ?= g++
CXXFLAGS ?= -O3 -std=c++17 -Wall -Wextra -Wno-unused-parameter -fPIC
LDFLAGS  ?= -shared
PYTHON   ?= $(if $(wildcard .venv/bin/python),.venv/bin/python,python3)

BUILD := build
SRC   := src
LIB   := $(BUILD)/libphash_engine.so
TEST  := $(BUILD)/native_test

.PHONY: all test clean fixture verify api-test run docker-up docker-down \
       inventory-test inventory-bench stress

all: $(LIB) $(TEST)

$(BUILD):
	mkdir -p $(BUILD)

$(LIB): $(SRC)/phash_engine.cpp $(SRC)/phash_inventory.cpp $(SRC)/phash_capi.cpp $(SRC)/phash_engine.h $(SRC)/phash_inventory.h $(SRC)/phash_capi.h | $(BUILD)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -o $@ $(SRC)/phash_engine.cpp $(SRC)/phash_inventory.cpp $(SRC)/phash_capi.cpp

$(TEST): $(SRC)/native_test.cpp $(SRC)/phash_engine.cpp $(SRC)/phash_inventory.cpp $(SRC)/phash_engine.h $(SRC)/phash_inventory.h | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ $(SRC)/native_test.cpp $(SRC)/phash_engine.cpp $(SRC)/phash_inventory.cpp

# Native C++ correctness + micro-benchmark.
test: $(TEST)
	$(TEST) 200000 32 5

# Fixed-seed fixture (200k versions, 32 queries, Python reference answers).
fixture:
	$(PYTHON) -I scripts/generate_fixture.py data

# End-to-end verification: both native routes vs the Python exhaustive
# reference before and after delist, plus timings and memory.
verify: $(LIB) fixture
	$(PYTHON) -I tests/run_verification.py

# Inventory correctness (Python oracle) + HTTP + concurrency.
inventory-test: $(LIB) fixture
	$(PYTHON) -I tests/test_inventory.py
	$(PYTHON) -I tests/stress_inventory.py

# Inventory acceptance benchmark (30x ref-search median, 64 MiB scratch).
inventory-bench: $(LIB) fixture
	$(PYTHON) -I scripts/benchmark_inventory.py

# HTTP-level tests via FastAPI TestClient.
api-test: $(LIB) fixture
	$(PYTHON) -I tests/test_api.py

# Full local verification suite.
stress: $(LIB) fixture
	$(PYTHON) -I tests/stress_concurrency.py
	$(PYTHON) -I tests/stress_inventory.py

# Local development server (outside Docker).
run: $(LIB) fixture
	$(PYTHON) -m uvicorn backend.app:app --host 0.0.0.0 --port 8000

docker-up:
	docker compose up --build

docker-down:
	docker compose down

clean:
	rm -rf $(BUILD)
