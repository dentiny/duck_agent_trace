#include "rust_ffi.hpp"

#include "agent_trace_ffi.h"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"

#include <cstdlib>
#include <cstring>

namespace duckdb {

using namespace duckdb_yyjson; // NOLINT(google-build-using-namespace)

namespace {

struct RustStringGuard {
	char *ptr = nullptr;
	~RustStringGuard() {
		if (ptr) {
			agent_trace_ffi_free_string(ptr);
		}
	}
	RustStringGuard(const RustStringGuard &) = delete;
	RustStringGuard &operator=(const RustStringGuard &) = delete;
};

[[noreturn]] void ThrowRustError(const string &message) {
	const auto lowered = StringUtil::Lower(message);
	if (StringUtil::Contains(lowered, "invalid") || StringUtil::Contains(lowered, "must not be") ||
	    StringUtil::Contains(lowered, "is required") || StringUtil::Contains(lowered, "does not exist") ||
	    StringUtil::Contains(lowered, "not found")) {
		throw InvalidInputException("%s", message);
	}
	throw IOException("%s", message);
}

} // namespace

YyJsonDoc CallRustFfi(RustFfiFn fn, const string &request_json, yyjson_val *&out_ok) {
	RustStringGuard guard {fn(request_json.data(), request_json.size())};
	if (!guard.ptr) {
		throw InternalException("agent_trace_ffi returned NULL response");
	}

	const size_t resp_len = std::strlen(guard.ptr);
	YyJsonDoc doc(yyjson_read(guard.ptr, resp_len, 0));
	if (!doc) {
		throw InternalException("agent_trace_ffi returned invalid JSON");
	}

	yyjson_val *root = yyjson_doc_get_root(doc.get());
	if (!root || !yyjson_is_obj(root)) {
		throw InternalException("agent_trace_ffi returned non-object JSON envelope");
	}

	if (yyjson_val *err_val = yyjson_obj_get(root, "error")) {
		const char *msg = yyjson_get_str(err_val);
		ThrowRustError(msg ? string(msg) : string("unknown agent_trace_ffi error"));
	}

	out_ok = yyjson_obj_get(root, "ok");
	if (!out_ok) {
		throw InternalException("agent_trace_ffi response missing 'ok' field");
	}
	return doc;
}

string WriteJsonMutDoc(yyjson_mut_doc *doc) {
	size_t len = 0;
	char *raw = yyjson_mut_write(doc, 0, &len);
	if (!raw) {
		throw InternalException("Failed to serialize JSON request for agent_trace_ffi");
	}
	string out(raw, len);
	std::free(raw); // NOLINT(cppcoreguidelines-no-malloc)
	return out;
}

void JsonAddString(yyjson_mut_doc *doc, yyjson_mut_val *obj, const char *key, const string &val) {
	yyjson_mut_obj_add_strncpy(doc, obj, key, val.data(), val.size());
}

void JsonAddOptString(yyjson_mut_doc *doc, yyjson_mut_val *obj, const char *key, const string &val) {
	if (!val.empty()) {
		JsonAddString(doc, obj, key, val);
	}
}

string JsonGetString(yyjson_val *obj, const char *key) {
	yyjson_val *val = yyjson_obj_get(obj, key);
	if (!val || !yyjson_is_str(val)) {
		return "";
	}
	return string(yyjson_get_str(val), yyjson_get_len(val));
}

int64_t JsonGetInt64(yyjson_val *obj, const char *key, int64_t default_val) {
	yyjson_val *val = yyjson_obj_get(obj, key);
	if (!val) {
		return default_val;
	}
	if (yyjson_is_sint(val)) {
		return yyjson_get_sint(val);
	}
	if (yyjson_is_uint(val)) {
		return static_cast<int64_t>(yyjson_get_uint(val));
	}
	return default_val;
}

bool JsonGetOptInt64(yyjson_val *obj, const char *key, int64_t &out) {
	yyjson_val *val = yyjson_obj_get(obj, key);
	if (!val || yyjson_is_null(val)) {
		return false;
	}
	if (yyjson_is_sint(val)) {
		out = yyjson_get_sint(val);
		return true;
	}
	if (yyjson_is_uint(val)) {
		out = static_cast<int64_t>(yyjson_get_uint(val));
		return true;
	}
	return false;
}

bool JsonGetOptDouble(yyjson_val *obj, const char *key, double &out) {
	yyjson_val *val = yyjson_obj_get(obj, key);
	if (!val || yyjson_is_null(val)) {
		return false;
	}
	if (yyjson_is_num(val)) {
		out = yyjson_get_num(val);
		return true;
	}
	return false;
}

} // namespace duckdb
