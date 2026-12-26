#pragma once

#include "duckdb/common/types.hpp"

namespace duckdb {

class Value;

bool IsBlankString(const string &input);
string ParseNonBlankString(const Value &value, const char *param_name);

} // namespace duckdb
