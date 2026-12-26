#include "trace_utils.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/value.hpp"

namespace duckdb {

bool IsBlankString(const string &input) {
	string trimmed = input;
	StringUtil::Trim(trimmed);
	return trimmed.empty();
}

string ParseNonBlankString(const Value &value, const char *param_name) {
	if (value.IsNull()) {
		throw InvalidInputException("%s must not be NULL", param_name);
	}
	auto result = StringValue::Get(value);
	if (IsBlankString(result)) {
		throw InvalidInputException("%s must not be empty", param_name);
	}
	return result;
}

} // namespace duckdb
