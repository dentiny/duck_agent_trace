#pragma once

#include "agent_trace_ffi.h"
#include "duckdb/common/string.hpp"

#include <cstdint>
#include <memory>

namespace duckdb {

inline AgentTraceStr ToFfiStr(const string &value) {
	return AgentTraceStr {value.empty() ? nullptr : value.data(), value.size()};
}

inline string FromFfiStr(AgentTraceStr view) {
	if (!view.ptr || view.len == 0) {
		return "";
	}
	return string(view.ptr, view.len);
}

template <typename T, void (*FreeFn)(T *)>
struct FfiDeleter {
	void operator()(T *ptr) const noexcept {
		if (ptr) {
			FreeFn(ptr);
		}
	}
};

using DiscoverResultPtr =
    std::unique_ptr<AgentTraceDiscoverResult, FfiDeleter<AgentTraceDiscoverResult, agent_trace_ffi_free_discover_result>>;
using ReadDeltasResultPtr = std::unique_ptr<
    AgentTraceReadDeltasResult, FfiDeleter<AgentTraceReadDeltasResult, agent_trace_ffi_free_read_deltas_result>>;
using NormalizeResultPtr = std::unique_ptr<
    AgentTraceNormalizeResult, FfiDeleter<AgentTraceNormalizeResult, agent_trace_ffi_free_normalize_result>>;

// Frees `err` (if non-null) and throws a DuckDB InvalidInputException or IOException when `rc != 0`.
void CheckFfiResult(int32_t rc, char *err);

} // namespace duckdb
