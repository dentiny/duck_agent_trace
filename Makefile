PROJ_DIR := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))

# Configuration of extension
EXT_NAME=agent_trace
EXT_CONFIG=${PROJ_DIR}extension_config.cmake

# Include the Makefile from extension-ci-tools
include extension-ci-tools/makefiles/duckdb_extension.Makefile

format-all:
	clang-format --sort-includes=0 -style=file -i $(shell find src/ rust/agent_trace_ffi/include/ -type f \( -iname '*.hpp' -o -iname '*.cpp' -o -iname '*.h' \))
	cargo fmt --manifest-path rust/agent_trace_ffi/Cargo.toml
	cmake-format -i CMakeLists.txt extension_config.cmake

.PHONY: format-all
