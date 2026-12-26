#include "rust_ffi.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"

namespace duckdb {

void CheckFfiResult(int32_t rc, char *err) {
	string message;
	if (err) {
		message = string(err);
		agent_trace_ffi_free_string(err);
	}
	if (rc == 0) {
		return;
	}
	if (message.empty()) {
		message = "unknown agent_trace_ffi error";
	}
	const auto lowered = StringUtil::Lower(message);
	if (StringUtil::Contains(lowered, "invalid") || StringUtil::Contains(lowered, "must not be") ||
	    StringUtil::Contains(lowered, "is required") || StringUtil::Contains(lowered, "does not exist") ||
	    StringUtil::Contains(lowered, "not found")) {
		throw InvalidInputException("%s", message);
	}
	throw IOException("%s", message);
}

} // namespace duckdb
