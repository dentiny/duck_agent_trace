PROJ_DIR := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))

# Configuration of extension
EXT_NAME=agent_trace
EXT_CONFIG=${PROJ_DIR}extension_config.cmake

# Formatting targets work without invoking the DuckDB build system.
FORMAT_TARGETS := format format-check
ifeq ($(filter-out $(FORMAT_TARGETS),$(or $(MAKECMDGOALS),all)),)
CPP_FILES := $(shell find src rust/agent_trace_ffi/include -type f \( -name '*.cpp' -o -name '*.hpp' -o -name '*.h' \))
CLANG_FORMAT ?= clang-format

.PHONY: $(FORMAT_TARGETS)

format:
	$(CLANG_FORMAT) -i $(CPP_FILES)
	cargo fmt --manifest-path rust/agent_trace_ffi/Cargo.toml

format-check:
	$(CLANG_FORMAT) --dry-run --Werror $(CPP_FILES)
	cargo fmt --manifest-path rust/agent_trace_ffi/Cargo.toml -- --check
else
# Include the Makefile from extension-ci-tools
include extension-ci-tools/makefiles/duckdb_extension.Makefile
endif
