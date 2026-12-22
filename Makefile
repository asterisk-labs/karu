SHELL := /bin/sh

CMAKE        ?= cmake
CTEST        ?= ctest
CLANG_FORMAT ?= clang-format
GCOVR        ?= gcovr

BUILD      ?= build
BUILD_TYPE ?= Release
JOBS       ?=
WERROR     ?= ON
PREFIX     ?= $(abspath $(BUILD)/stage)

ASAN_BUILD     ?= build-asan
TSAN_BUILD     ?= build-tsan
COVERAGE_BUILD ?= build-coverage
BENCHMARK_BUILD ?= build-benchmarks
FUZZ_BUILD     ?= build-fuzz
FUZZ_TIME      ?= 60
FUZZERS        := resolve http_response http_transfer credential_response ini
PACKAGE_BUILD  ?= $(BUILD)/package-test

SYSTEM_NAME := $(shell uname -s 2>/dev/null)
ifeq ($(SYSTEM_NAME),Darwin)
ASAN_RUNTIME_OPTIONS ?= halt_on_error=1
else
ASAN_RUNTIME_OPTIONS ?= detect_leaks=1:halt_on_error=1
endif

CMAKE_FLAGS ?=
PARALLEL := --parallel $(JOBS)

CHANGED_SOURCES := $(shell \
	(git diff --name-only --diff-filter=ACMR HEAD -- benchmarks include src tests; \
	 git ls-files --others --exclude-standard -- benchmarks include src tests) | \
	sort -u | awk '/\.(c|h|cpp|hpp)$$/')

.DEFAULT_GOAL := all

.PHONY: help all configure build test debug release install package-test \
	test-asan test-tsan coverage benchmark fuzz check format format-check clean

help: ## Show the available targets and configuration variables
	@awk 'BEGIN {FS = ":.*## "; print "Karu development targets:\n"} \
		/^[a-zA-Z0-9_-]+:.*## / {printf "  %-16s %s\n", $$1, $$2} \
		END {print "\nVariables: BUILD, BUILD_TYPE, JOBS, WERROR, PREFIX, CMAKE_FLAGS, FUZZ_TIME"}' \
		$(MAKEFILE_LIST)

all: build ## Configure and build Karu

configure: ## Configure BUILD with tests enabled
	$(CMAKE) -S . -B "$(BUILD)" \
		-DCMAKE_BUILD_TYPE="$(BUILD_TYPE)" \
		-DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
		-DKARU_BUILD_TESTS=ON \
		-DKARU_WERROR="$(WERROR)" $(CMAKE_FLAGS)

build: configure ## Build Karu
	$(CMAKE) --build "$(BUILD)" --config "$(BUILD_TYPE)" $(PARALLEL)

test: build ## Build and run the component tests
	$(CTEST) --test-dir "$(BUILD)" --build-config "$(BUILD_TYPE)" --output-on-failure

debug: ## Build and test a Debug configuration in build-debug
	$(MAKE) test BUILD=build-debug BUILD_TYPE=Debug

release: ## Build and test a Release configuration in build-release
	$(MAKE) test BUILD=build-release BUILD_TYPE=Release

install: build ## Install Karu into PREFIX (defaults to BUILD/stage)
	$(CMAKE) --install "$(BUILD)" --config "$(BUILD_TYPE)" --prefix "$(PREFIX)"

package-test: install ## Build and test external C and C++ package consumers
	$(CMAKE) -S tests/package -B "$(PACKAGE_BUILD)" \
		-DCMAKE_BUILD_TYPE="$(BUILD_TYPE)" \
		-DCMAKE_PREFIX_PATH="$(PREFIX)" $(CMAKE_FLAGS)
	$(CMAKE) --build "$(PACKAGE_BUILD)" --config "$(BUILD_TYPE)" $(PARALLEL)
	$(CTEST) --test-dir "$(PACKAGE_BUILD)" --build-config "$(BUILD_TYPE)" --output-on-failure

test-asan: ## Run tests with AddressSanitizer and UndefinedBehaviorSanitizer
	$(CMAKE) -S . -B "$(ASAN_BUILD)" \
		-DCMAKE_BUILD_TYPE=Debug \
		-DKARU_BUILD_TESTS=ON \
		-DKARU_WERROR="$(WERROR)" \
		-DKARU_SANITIZE=address,undefined $(CMAKE_FLAGS)
	$(CMAKE) --build "$(ASAN_BUILD)" --config Debug $(PARALLEL)
	ASAN_OPTIONS="$(ASAN_RUNTIME_OPTIONS)" \
	UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
	$(CTEST) --test-dir "$(ASAN_BUILD)" --build-config Debug --output-on-failure

test-tsan: ## Run tests with ThreadSanitizer
	$(CMAKE) -S . -B "$(TSAN_BUILD)" \
		-DCMAKE_BUILD_TYPE=Debug \
		-DKARU_BUILD_TESTS=ON \
		-DKARU_WERROR="$(WERROR)" \
		-DKARU_SANITIZE=thread $(CMAKE_FLAGS)
	$(CMAKE) --build "$(TSAN_BUILD)" --config Debug $(PARALLEL)
	TSAN_OPTIONS=halt_on_error=1 \
	$(CTEST) --test-dir "$(TSAN_BUILD)" --build-config Debug --output-on-failure

coverage: ## Write GCC line coverage reports to build-coverage
	$(CMAKE) -S . -B "$(COVERAGE_BUILD)" \
		-DCMAKE_BUILD_TYPE=Debug \
		-DKARU_BUILD_TESTS=ON \
		-DKARU_COVERAGE=ON $(CMAKE_FLAGS)
	$(CMAKE) --build "$(COVERAGE_BUILD)" --parallel $(JOBS)
	$(CTEST) --test-dir "$(COVERAGE_BUILD)" --output-on-failure
	$(GCOVR) --root . --filter '^src/' --print-summary "$(COVERAGE_BUILD)" \
		--gcov-ignore-parse-errors negative_hits.warn_once_per_file \
		--xml "$(COVERAGE_BUILD)/coverage.xml" --xml-pretty \
		--html-details "$(COVERAGE_BUILD)/coverage.html"

benchmark: ## Run the coalescing planner benchmark
	$(CMAKE) -S . -B "$(BENCHMARK_BUILD)" \
		-DCMAKE_BUILD_TYPE=Release \
		-DKARU_BUILD_BENCHMARKS=ON \
		-DKARU_WERROR="$(WERROR)" $(CMAKE_FLAGS)
	$(CMAKE) --build "$(BENCHMARK_BUILD)" --config Release \
		--target karu_coalescing_benchmark $(PARALLEL)
	"$(BENCHMARK_BUILD)/benchmarks/karu_coalescing_benchmark"

fuzz: ## Build the libFuzzer targets with Clang and run each for FUZZ_TIME seconds
	$(CMAKE) -S . -B "$(FUZZ_BUILD)" \
		-DCMAKE_BUILD_TYPE=RelWithDebInfo \
		-DKARU_FUZZ=ON \
		-DKARU_WERROR="$(WERROR)" $(CMAKE_FLAGS)
	$(CMAKE) --build "$(FUZZ_BUILD)" $(PARALLEL)
	@set -e; for name in $(FUZZERS); do \
		mkdir -p "$(FUZZ_BUILD)/corpus/$$name"; \
		"$(FUZZ_BUILD)/tests/fuzz/karu_fuzz_$$name" -max_total_time=$(FUZZ_TIME) \
			-artifact_prefix="$(FUZZ_BUILD)/$$name-" \
			"$(FUZZ_BUILD)/corpus/$$name" "tests/fuzz/corpus/$$name"; \
	done

check: ## Run the complete local validation suite
	$(MAKE) test
	$(MAKE) package-test
	$(MAKE) test-asan
	$(MAKE) test-tsan

format: ## Format changed C and C++ sources with clang-format
	@if [ -n "$(CHANGED_SOURCES)" ]; then \
		$(CLANG_FORMAT) -i $(CHANGED_SOURCES); \
	fi

format-check: ## Verify formatting of changed C and C++ sources
	@if [ -n "$(CHANGED_SOURCES)" ]; then \
		$(CLANG_FORMAT) --dry-run --Werror $(CHANGED_SOURCES); \
	fi

clean: ## Remove only Makefile-managed build directories
	$(CMAKE) -E rm -rf build build-debug build-release build-asan build-tsan build-coverage \
		build-benchmarks build-fuzz
