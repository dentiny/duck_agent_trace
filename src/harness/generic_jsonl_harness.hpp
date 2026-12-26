#pragma once

#include "harness/jsonl_trace_harness.hpp"

namespace duckdb {

class GenericJsonlHarness final : public JsonlTraceHarness {
public:
	explicit GenericJsonlHarness(string name_p);
	string Name() const override;

private:
	string name;
};

} // namespace duckdb
