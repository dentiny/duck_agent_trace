#pragma once

#include "duckdb/common/types.hpp"
#include "duckdb/common/unique_ptr.hpp"
#include "duckdb/common/vector.hpp"
#include "trace_harness.hpp"

namespace duckdb {

class TraceHarnessFactory {
public:
	//! Returns all built-in harnesses (codex, claude-code, antigravity, cursor).
	static const vector<unique_ptr<TraceHarness>> &GetBuiltinHarnesses();

	//! Creates a harness instance for `name` (built-in implementation if known, otherwise generic JSONL harness).
	static unique_ptr<TraceHarness> Create(const string &name);
};

} // namespace duckdb
