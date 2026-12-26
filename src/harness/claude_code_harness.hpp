#pragma once

#include "harness/jsonl_trace_harness.hpp"

namespace duckdb {

class ClaudeCodeHarness final : public JsonlTraceHarness {
public:
	string Name() const override;
	string DefaultRoot(FileSystem &fs, const string &home_dir) const override;

protected:
	string ExtractSessionId(const string &file_path, const vector<string> &rel_parts) const override;
};

} // namespace duckdb
