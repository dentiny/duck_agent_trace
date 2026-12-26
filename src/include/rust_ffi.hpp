#pragma once

#include "agent_trace_ffi.h"
#include "duckdb/common/string.hpp"
#include "duckdb/common/types/value.hpp"

#include <cstdint>
#include <memory>
#include <optional>

namespace duckdb {

inline AgentTraceStr ToFfiStr(const string &value) {
	return AgentTraceStr {value.empty() ? nullptr : value.data(), value.size()};
}

inline AgentTraceOptU64 ToFfiOptU64(std::optional<uint64_t> value) {
	return value ? AgentTraceOptU64 {true, *value} : AgentTraceOptU64 {false, 0};
}

inline string FromFfiStr(AgentTraceStr view) {
	return (view.ptr && view.len > 0) ? string(view.ptr, view.len) : "";
}

// Converts an FFI string slice to a non-null DuckDB VARCHAR Value (empty string stays "").
inline Value FfiVarchar(AgentTraceStr view) {
	return Value(FromFfiStr(view));
}

// Converts an optional FFI string slice to a nullable DuckDB VARCHAR Value (empty -> SQL NULL).
inline Value FfiNullableVarchar(AgentTraceStr view) {
	return (view.ptr && view.len > 0) ? Value(string(view.ptr, view.len)) : Value(LogicalType::VARCHAR);
}

template <typename T, void (*FreeFn)(T *)>
struct FfiDeleter {
	void operator()(T *ptr) const noexcept {
		if (ptr) {
			FreeFn(ptr);
		}
	}
};

using SyncLanceResultPtr =
    std::unique_ptr<AgentTraceSyncLanceResult,
                    FfiDeleter<AgentTraceSyncLanceResult, agent_trace_ffi_free_sync_lance_result>>;

// Frees `err` (if non-null) and throws a DuckDB InvalidInputException or IOException when `rc != 0`.
void CheckFfiResult(int32_t rc, char *err);

} // namespace duckdb
